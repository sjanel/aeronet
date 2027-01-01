# HTTP client

`HttpClient` is a synchronous HTTP/1.1 and HTTP/2 client built on the same transport, TLS, compression, and HPACK layers as the server. It is meant for service-to-service calls, health checks, fetching key sets or configuration, and tests that exercise a live server.

The client is built when the `AERONET_ENABLE_HTTP_CLIENT` CMake option is `ON` (the default). HTTPS requires `AERONET_ENABLE_OPENSSL`, and HTTP/2 requires `AERONET_ENABLE_HTTP2`. Include `<aeronet/http-client.hpp>`, or the `<aeronet/aeronet-client.hpp>` umbrella header. Its `HttpClientConfig` is described in the [client configuration reference](../reference/client-configuration.md); with Glaze, it can be loaded from a [JSON or YAML file](json-and-config-files.md#client-configuration-files).

## A first request

```cpp
#include <aeronet/http-client.hpp>

#include <string_view>

HttpClient client;
const HttpClientResult result = client.get("https://example.com/health");
if (result) {
  const HttpResponse& response = *result;
  const auto status = response.status();
  const std::string_view contentType = response.headerValueOrEmpty(http::ContentType);
  const std::string_view body = response.bodyInMemory();  // de-chunked and decompressed
} else {
  const std::string_view reason = ErrcToStr(result.error());  // e.g. "operation timed out"
}
```

`get()`, `head()`, `post()`, `put()`, and `del()` cover the common cases. `post()` and `put()` copy a body of up to 16 KiB next to the headers, and send a larger one from your buffer, without copy. The [client example](../../examples/client-minimal.cpp) prints the status, headers, and body of any URL.

## Error model

Every request returns an `HttpClientResult`, a `std::expected<HttpResponse, HttpClientErrc>`. A request that completes holds the `HttpResponse`, **whatever its status**: a `404` or a `503` is a response, not an error. A request that cannot complete holds an `HttpClientErrc`, and never throws:

| `HttpClientErrc` | Cause |
| --- | --- |
| `invalidUrl` | Malformed or unsupported URL, or redirect `Location`. |
| `connectFailed` | DNS resolution or TCP connection failure, connection timeout included. |
| `tlsError` | TLS handshake failure, certificate verification included. |
| `timeout` | TLS handshake, request write, or response read not completed in time (see [Timeouts](#timeouts)). |
| `writeError`, `ioError` | Transport write failure, internal I/O failure. |
| `connectionClosed` | Connection closed (or HTTP/2 stream reset) by the peer before a complete response, such as a body shorter than its `Content-Length`, or a body delimited by the close of the connection that a reset, or over TLS a close without `close_notify`, may have cut (see [Connections](#connections)). |
| `malformedResponse` | Response that cannot be parsed, or body that cannot be decoded: corrupt or truncated content coding, unsupported `Content-Encoding`. Over HTTP/1.1, also a status line whose version is not `HTTP/1.x` (a higher minor version, such as `HTTP/1.2`, is processed as HTTP/1.1). Over HTTP/2, also a body longer or shorter than its `content-length`, an interim `1xx` response ending its stream, which no final response can follow, a `101` status, which HTTP/2 does not have (§8.6), `DATA` received before the head of the final response (RFC 9113 §8.1), `DATA` holding content in a response without content (to `HEAD`, a `204` or a `304`, §8.1.1), a pseudo-header field other than `:status` in a response head (§8.3.2), trailers holding a pseudo-header field or not ending the stream (§8.1), and a response that breaks the protocol on its stream, such as a field section with an upper-case field name or a stream flow-control window exceeded. |
| `responseTooLarge` | Response larger than `maxResponseBytes`, or whose decoding exceeds the [decompression limits](../guides/compression.md#request-body-decompression) (`maxCompressedBytes`, `maxDecompressedBytes`, `maxExpansionRatio` of `HttpClientConfig::decompression`). Over HTTP/2, also a response head or trailers larger than `http2.maxHeaderListSize`. |
| `aborted` | Transfer stopped by the [`ResponseBodySink`](#streaming-response-bodies) of the request. |
| `protocolUnsupported` | The server selected a protocol this build cannot speak, such as `h2` without HTTP/2 support. |
| `proxyError` | The forward proxy refused or failed to open the tunnel. |
| `addressBlocked` | Request made for a web page (`PageRequestContext::addressSpace`) to a server less public than it may reach: no address of the server was connected to (see [Local network access](web.md#local-network-access)). |

`ErrcToStr()` returns a description for logs. Exceptions are reserved for setup errors: an invalid configuration, or a TLS setup failure (an unreadable CA file or client certificate) throws `HttpClientException` when the client is built or at its first HTTPS request, and `makeRequest()` throws `std::invalid_argument` for a malformed URL. An `https` URL in a build without OpenSSL throws `std::logic_error`.

## Requests

`makeRequest()` returns an `HttpRequest` pre-filled with the client's global headers (`user-agent: aeronet` by default), to complete before passing it to `request()`:

```cpp
#include <aeronet/http-client.hpp>

#include <utility>

HttpClient client;
auto request = client.makeRequest(http::Method::POST, "https://api.example.com/orders");
request.headerAddLine("x-request-id", "4f1c2a").body(R"({"item":"book","quantity":2})", "application/json");
const HttpClientResult created = client.request(std::move(request));
```

`makeRequest()` throws `std::invalid_argument` for a URL it cannot request: not `http` or `https`, with user info, port 0, a host longer than 65535 bytes or that is not a name, an IPv4 address or an IPv6 address in brackets (RFC 3986 §3.2.2: letters, digits, `-._~!$&'()*+,;=` and percent-escapes, so that no space nor control character can split the head of the request; an IPv6 address of its grammar, which `[:]` is not, as the server requires), or a request target with a space, a control character, an incomplete percent-escape or beyond the length limit. `HttpRequest::IsValidUrl(url)` tells it beforehand, without exception.

`target(t)` replaces the request target with an origin-form target (`/path?query`, `?query` being sent as `/?query`) or `*` (asterisk-form, for `OPTIONS *`), and throws `std::invalid_argument` for another one. Through a cleartext [proxy](#forward-proxy), `target()` returns the absolute-form (`http://host:80/path`, `http://host:80` for `*`), and the setter takes either form for the origin of the request. An h2c request, which goes through a tunnel, keeps the origin-form.

Header names are lower-case, which literals are checked for at compile time. Header values are limited to visible ASCII characters, spaces and tabs: other bytes throw `std::invalid_argument`. The headers the client writes itself (`host`, `content-length`, `content-type`, `te`, `trailer`, `transfer-encoding`, `upgrade`) throw `std::invalid_argument` too when added, appended to or replaced, but `header("host", value)`, which replaces the `Host` header. `headerInlineAddLine(name, maxLen, writer)` adds a header whose value is written in place by a callback, without copy (it receives a pointer to `maxLen` bytes and returns the number written, 0 adding an empty value), before the body: once a body is set, it throws `std::logic_error`. The body can be set from a string view (copied), an owned `std::string`, `std::vector` or `std::unique_ptr` buffer (moved, without copy), a static buffer with `bodyStatic()` (referenced, without copy), JSON or YAML serialization with `bodyJson()` / `bodyYaml()` (see [JSON and configuration files](json-and-config-files.md)), or written in place with `bodyInlineSet()`. `makeRequest(method, url, body, type)` sets the body directly, copied or moved the same way: `client.makeRequest(http::Method::POST, url, std::move(json), "application/json")` does not copy `json`. Trailers are added with `trailerAddLine()`, which throws `std::invalid_argument` for the fields forbidden in trailers (RFC 9110 §6.5.1: `content-length`, `host`, `authorization`..., see [Trailers](../guides/responses.md#trailers)).

A body can also come from an open file, which is streamed without being loaded in memory: with `sendfile()` on cleartext HTTP/1.1, by bounded reads encrypted on the fly over TLS, and as DATA frames under flow control over HTTP/2.

```cpp
#include <aeronet/file.hpp>
#include <aeronet/http-client.hpp>

#include <utility>

HttpClient client;
auto upload = client.makeRequest(http::Method::PUT, "https://storage.example.com/reports/2026-10.pdf");
upload.file(File("/var/reports/2026-10.pdf"), "application/pdf");  // or file(file, offset, length, type)
const HttpClientResult stored = client.request(std::move(upload));
```

### Sending a request several times

`request()` also takes a request to keep, by const reference, and leaves it as it was, to send it again:

```cpp
#include <aeronet/http-client.hpp>

HttpClient client;
const auto poll = client.makeRequest(http::Method::GET, "https://api.example.com/jobs/42");
for (int attempt = 0; attempt < 3; ++attempt) {
  const HttpClientResult job = client.request(poll);
}
```

It is sent from its own buffers, without copying its headers nor its body. The client copies it, with its body in memory, when what it sends has to differ:

- a redirect is followed;
- the client compresses the body as it sends it ([`requestCompression`](#compression)): set the body with `body(std::string_view)` to compress it once, when it is set, instead of each time;
- a server refuses the expectation of the request with a `417` (see [below](#early-responses-and-expect-100-continue));
- over HTTP/1.1, the request has trailers, sent as a chunked body.

Over HTTP/1.1, the headers, with a body of up to 16 KiB stored behind them, are also copied to a buffer of the client when it adds a line to them: the cookies of the [jar](#cookies), or `connection: close` without keep-alive.

A request sent once is better moved, `request(std::move(req))`, which never copies it. A kept request must not change before `request()` returns, nor in the callbacks of its [sink](#streaming-response-bodies).

### Early responses and `Expect: 100-continue`

A server may answer a request before receiving all of its body, such as with a `413` for a body larger than it accepts, then stop reading it or close the connection. While it sends a body over HTTP/1.1, the client watches the connection for such a response (RFC 9112 §9.5): a final status from `300` stops the upload, and the response is returned once received, its connection being closed instead of pooled. A `2xx` response does not stop the upload, as the server may still read the body, and it is read as it arrives: a server sending it while reading the body, such as an echo, never waits for the end of the upload, and a sink receives its body meanwhile. When a write fails because the server closed the connection, the response it sent before is returned too, instead of `writeError`: on Linux only, as other systems drop the bytes received before a connection reset. A server closing the connection without answering fails the request at once, with `writeError` when a write of the request failed and `connectionClosed` otherwise, also over TLS without `close_notify`, unless the request is idempotent and its connection was pooled (see [Connections](#connections)).

To avoid sending a large body for nothing, a request can carry the `Expect: 100-continue` header (RFC 9110 §10.1.1):

```cpp
#include <aeronet/file.hpp>
#include <aeronet/http-client.hpp>

#include <utility>

HttpClient client;
auto upload = client.makeRequest(http::Method::PUT, "https://storage.example.com/reports/2026-10.pdf");
upload.headerAddLine(http::Expect, http::h100_continue).file(File("/var/reports/2026-10.pdf"), "application/pdf");
const HttpClientResult stored = client.request(std::move(upload));
```

Over HTTP/1.1, the client then sends the head of the request alone, and its body once the server answered `100 Continue`, or after `expectContinueTimeout` (1 s by default) without answer, as from a server ignoring expectations. A final response received meanwhile answers the request: the body is not sent, and the connection is closed. A `417 Expectation Failed`, which tells that a server along the way does not support expectations, makes the client repeat the request without its expectation. Over HTTP/2, the body is sent right away, which RFC 9110 allows, and the `100 Continue` of the server is skipped.

The expectation (the `Expect` value `100-continue`, case-insensitive) is only meaningful with a body, as a request without content must not carry it: it cannot be one of the `globalHeaders`, and a redirect turning the request into a body-less `GET` removes it.

## Responses

The response is an `HttpResponse`, the same type the server builds. `status()`, `headers()`, `headerValueOrEmpty()`, and `bodyInMemory()` read it. Header names are lower-case. The body is complete when the request returns: chunked transfer coding is removed, a compressed body is decoded (its `Content-Encoding` header replaced by headers telling how it was received, also for an empty body, see [Decoded bodies](#decoded-bodies)), and `Content-Type` and `Content-Length` describe the decoded body. A response without content (to `HEAD`, a `204` or a `304`) keeps its `Content-Type` and `Content-Length` as received, with its `Content-Encoding`: they describe the content that a `GET` would receive (RFC 9110 §8.6, §9.3.2). Codings given on several `Content-Encoding` lines form a single list (RFC 9110 §5.3), decoded whole. Other headers keep their received values, except the codings of a `Content-Encoding` kept (decompression disabled), which are lower-cased as they are case-insensitive and gathered in a single line. Except `Content-Encoding` and `Content-Length`, which fails the request with `malformedResponse` when repeated (RFC 9110 §8.6), a repeated header keeps each of its lines, over HTTP/2 as over HTTP/1.1, and the last valid one of repeated `Content-Type` lines describes the body (`RepeatedResponseFieldsKeepTheirLines` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp)). The trailers of a response are discarded, over HTTP/1.1 as over HTTP/2, and `trailers()` is empty: a client must not merge them into the headers (RFC 9110 §6.5.2), where a `content-type` or `content-encoding` trailer would describe the body in place of its head, and a `set-cookie` or `location` one would reach the cookie jar and the redirects (`ResponseTrailersAreDiscarded` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp)). A received value may contain the bytes `0x80` to `0xFF` (`obs-text`, RFC 9110 §5.5), such as a raw UTF-8 file name in `content-disposition`, kept as is, except in `Content-Type`: an invalid media type (with such bytes, or shorter than 3 characters) is ignored, as `HttpResponse` only holds the values aeronet could send, and the body is then `application/octet-stream` as without `Content-Type` (`InvalidContentTypeIsIgnored` in [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp)). Over HTTP/1.1, a value with a control character other than a tab fails the request with `malformedResponse`, and so does a malformed chunk-size line: unlike the server, the client accepts spaces and tabs around a chunk size, as some servers pad it.

Over HTTP/1.1, the interim `1xx` responses preceding the final one, such as `103 Early Hints`, are skipped with their headers: only those of the final response are returned. `reason()` is the reason phrase of the final response, without surrounding whitespace, empty when absent. Over HTTP/1.1, the status line must be `HTTP/1.x`, a space, a 3-digit status code from `100` to `599`, then a space and the reason phrase, both optional (RFC 9112 §4), or the request fails with `malformedResponse`. A reason phrase with a control character other than a tab fails it too, while one with bytes above `0x7F` is ignored (`reason()` is empty), as a client should ignore its content and `HttpResponse` only holds the characters aeronet sends. Over HTTP/2, responses have no reason phrase.

The whole response is buffered, up to `maxResponseBytes` (64 MiB by default), unless its body is [streamed to a sink](#streaming-response-bodies). Over HTTP/1.1, a `Content-Length` above it fails with `responseTooLarge` without receiving the body (`HttpClientRawServerTest.AnnouncedBodyAboveMaxResponseBytesIsRefusedAtOnce`). Over HTTP/1.1, a chunk-size or trailer line of a chunked body, streamed or not, fails with `responseTooLarge` when longer than `maxResponseBytes + 1` bytes (CRLF included), whatever the reads it arrives in (`ChunkedLinesBeyondMaxResponseBytesAreTooLarge` in [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp)). Buffered, the whole framing of a chunked body (chunk-size lines, the CRLF after the data of each chunk, trailers) may take up to `maxResponseBytes` plus 5 bytes per byte of data, as on the server, and fails with `responseTooLarge` beyond (`ChunkedFramingOfABufferedBodyIsBounded`). The body takes over the client's receive buffer instead of being copied: chunked responses hand over their de-framing buffer, decompressed responses the decoder output, and the HTTP/2 responses that are not received directly in the `HttpResponse` (see [HTTP/2](#http2)) their DATA buffer. The status line and headers of an HTTP/1.1 response of ordinary size, with a small body, are stored in a single allocation. The client keeps an empty buffer of the same capacity for the next exchange. A body of at most 4 KiB is copied next to the headers instead. Over HTTP/1.1, the receive buffer grows at once to the size of a body of known length (`Content-Length`) and the room of one more read (`minReadChunkBytes`): a body of 1 MiB and 123 bytes leaves about 1 MiB and 16 KiB in the response and in the client, not twice the body (`HttpClientE2ETest.Http11ReceiveBufferGrowsToTheBodyLength`). It grows by 1 MiB at most before the bytes arrive, then doubles each time they fill it, as a server may announce more than it sends (`HttpClientRawServerTest.AnnouncedBodyIsNotAllocatedBeforeItIsReceived`). The chunks of a chunked body leave it as they arrive: it stays within 64 KiB, or `minReadChunkBytes` if larger (`HttpClientRawServerTest.LargeChunkedBodyDoesNotStayInTheReceiveBuffer`).

## Streaming response bodies

To download a body too large to hold in memory, or to process it while it arrives, give the request a `ResponseBodySink` (`<aeronet/response-body-sink.hpp>`, included by `<aeronet/http-client.hpp>`). The client then delivers the body piece by piece, de-chunked and decoded like a buffered body, and only keeps one read of it in memory whatever its size. The returned `HttpResponse` holds the status and headers only.

```cpp
#include <aeronet/http-client.hpp>

#include <chrono>
#include <cstdio>
#include <string_view>

// Writes the body of a 200 response to a file as it arrives.
class FileSink final : public ResponseBodySink {
 public:
  explicit FileSink(std::FILE* file) noexcept : _file(file) {}

  bool onHead(const HttpResponse& head, const ResponseBodyInfo& body) override {
    if (body.sizeKnown()) {
      std::printf("downloading %zu bytes of %.*s\n", body.size, static_cast<int>(body.contentType.size()),
                  body.contentType.data());
    }
    return head.status() == http::StatusCodeOK;  // otherwise stop: the request fails with aborted
  }

  bool onBody(std::string_view chunk) override {
    return std::fwrite(chunk.data(), 1, chunk.size(), _file) == chunk.size();  // stop on a write error
  }

 private:
  std::FILE* _file;
};

int main() {
  HttpClientConfig config;
  config.requestTimeout = std::chrono::hours{1};        // the whole download
  config.inactivityTimeout = std::chrono::seconds{30};  // but fail fast when it stalls
  HttpClient client(config);

  std::FILE* file = std::fopen("export.csv", "wb");
  if (file == nullptr) {
    return 1;
  }
  FileSink sink(file);
  const HttpClientResult result = client.get("https://exports.example.com/2026-10.csv", sink);
  std::fclose(file);
  return result ? 0 : 1;  // ErrcToStr(result.error()) tells why it failed
}
```

`request(request, sink)` does the same for any request. The sink sees one response per request, the final one:

- `onHead()` is called once, before any body byte, with the status and headers, and a `ResponseBodyInfo` describing the body. A decoded body has no `Content-Encoding` header anymore, but the headers telling how it was received (see [Decoded bodies](#decoded-bodies)).
    - `contentType` is the media type of the body: its `Content-Type`, `application/octet-stream` when absent, empty when the head announces no body (`HEAD` request, `204`, `304`) or an empty one.
    - `size` is the exact number of bytes `onBody()` will deliver, when known in advance (`sizeKnown()`): the `Content-Length` of a body delivered as received, the size of a buffered body (see below), `0` for an empty body. It is `ResponseBodyInfo::kUnknownSize` for a chunked body, a body delimited by the closing of the connection, or one decoded as it arrives, whose `Content-Length` counts the coded bytes. A body shorter than announced fails (`connectionClosed` over HTTP/1.1, `malformedResponse` over HTTP/2), and a sink never receives more.
- `onBody()` receives the consecutive pieces of the body, never empty. A piece is only valid during the call. A body without content coding is delivered from the client's receive buffer, without copy: what each read brought, or, for a chunked body, each chunk (or the part of it received) of at least 1 KiB, the smaller chunks received in a row being gathered and delivered together.
- Either callback returns `false` to stop the transfer: the request then fails with `aborted`. Over HTTP/1.1, a connection stopped while receiving the body is closed. Over HTTP/2, only the stream is reset (`CANCEL`), and the connection stays pooled.
- The responses of followed redirects and of statuses retried by the [retry policy](#retries) are buffered and discarded as usual, never given to the sink. A body with stacked content codings (`Content-Encoding: gzip, br`) is buffered, decoded whole, then delivered in one piece, from the client's buffers (without copy). These buffered bodies are bounded by `maxResponseBytes` and the decompression limits as usual. A content coding the client cannot decode fails with `malformedResponse` before the body is received.
- Once `onHead()` was called, the request is never retried: a failure leaves the sink with a partial body. A body cut short fails with `connectionClosed`, a truncated or corrupt content coding with `malformedResponse`.
- For a streamed body, `maxResponseBytes` only bounds the head, and `maxCompressedBytes` does not apply. The decoded size is still bounded by `maxDecompressedBytes`, and its ratio to the coded size by `maxExpansionRatio` (`responseTooLarge`): while the body arrives, the ratio is checked against at least one `decoderChunkSize` of coded bytes, so that a very compressible start does not stop a body whose overall ratio is fine. The decoder stops as soon as it exceeds them, so a compression bomb is not inflated before being refused.
- The [response cache](#response-cache) is not used.

The callbacks run on the thread of the request, and must not use the `HttpClient` making it. An exception thrown by a callback propagates out of `request()`, and the connection is closed. On Linux, `SIGPIPE` is blocked during the request: a callback writing to a closed pipe or socket gets `EPIPE`, and can return `false`. Test: `HttpClientSinkE2ETest.WriteToAClosedPipeStopsTheTransferWithoutSigpipe` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp).

## Timeouts

`connectTimeout` (10 s) bounds the TCP connection, which then fails with `connectFailed`, and the TLS handshake. `requestTimeout` (30 s) bounds the whole exchange once connected, whatever its progress. `inactivityTimeout` (60 s, like the idle timeout of common load balancers and proxies) bounds each wait for the connection to send or receive a byte: combined with a large `requestTimeout`, a long download completes as long as data keeps flowing, while a stalled one fails fast. As the default `requestTimeout` is shorter, it only takes effect once `requestTimeout` is raised above it. It must be positive: to rely on `requestTimeout` alone, give both the same value. `std::chrono::milliseconds::max()` disables `requestTimeout`, `inactivityTimeout` or `expectContinueTimeout` (which then waits for the `100 Continue` until `requestTimeout`). An expired TLS handshake, request or inactivity timeout ends the request with `timeout`.

## Connections

Connections are pooled per origin (scheme, host, and port) and reused while they stay idle less than `keepAliveTimeout` (30 seconds by default), up to `maxIdleConnectionsPerHost` (8) idle connections per origin. A pooled connection the server closed in the meantime is detected before the request is sent (except by an idempotent [HTTP/2](#http2) request without body made at once after another), and the request goes out on a new connection, which is always safe since nothing was transmitted. The server may also close it as the request arrives, its idle timeout expiring then: the request gets no byte of a response (over HTTP/2, no `HEADERS`, a server breaking the protocol before them counting as a close). An idempotent request (`GET`, `HEAD`, `PUT`, `DELETE`, `OPTIONS`, `TRACE`) is then sent again on a new connection, as RFC 9112 §9.3.1 allows, without consuming the [retry](#retries) budget. Another method fails with `connectionClosed` or `writeError`, since the server may have processed it.

An HTTP/2 server can tell that it did not process a request, by a `GOAWAY` whose last stream is below the stream of the request (sent by a server closing an idle connection, aeronet included, or draining), or by a `RST_STREAM` with `REFUSED_STREAM` (a server at a stream or memory limit). Such a refused request is sent again whatever its method, `POST` included (RFC 9113 §8.7), as one never sent: on a new connection, freely when it was refused on a pooled connection, otherwise as a [retry](#retries) consuming the budget. A refused request does not keep its connection, its refusal being usually tied to it.

An HTTP/2 connection that is not kept (`keepAlive` disabled, or a `GOAWAY` received) is closed right after a complete response, without acknowledging the `SETTINGS` received with it: a system call less. A `RST_STREAM` is still sent, when the response fails or ends before the upload.

An HTTP/1.1 connection goes back to the pool only when its exchange allows it: not after a request with the `close` option in a `Connection` header, even when the server keeps the connection open (RFC 9112 §9.6, `UserConnectionCloseIsTheLastRequestOfTheConnection` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp)), nor after a response with `Connection: close` or an HTTP/1.0 response without `Connection: keep-alive`. A body delimited by the close of the connection ends it too: one without `Content-Length` nor chunked framing, one whose `Transfer-Encoding` does not end with `chunked` (RFC 9112 §6.3), and the body of an HTTP/1.0 response with a `Transfer-Encoding`, whose framing is faulty (RFC 9112 §6.1). In these last two cases, a `Content-Length` is ignored. Such a body is complete after an orderly close only (a TCP FIN, over TLS preceded by a `close_notify`): a reset, or over TLS a close without `close_notify`, may have cut it, on purpose with a truncation attack, and fails the request with `connectionClosed` (RFC 9112 §8, §9.8), as it fails `upgrade()` with the body of a refusal (`ResetEndsNoBodyDelimitedByTheClose` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp) and [upgrade-handshake_test.cpp](../../aeronet/client/test/upgrade-handshake_test.cpp), `CloseWithoutCloseNotifyEndsNoBodyDelimitedByTheClose` in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp)). A chunked body is still read when the response also has a `Content-Length`, which chunked framing overrides, but the connection is closed after it: both headers together may be an attempt at response splitting (RFC 9112 §11.1).

Bytes received after the end of a response cannot be a response of their own, since the client sent no other request: they come from a framing error of the server, such as a `Content-Length` shorter than the body, or a body sent with a `204`, a `304` or the response to `HEAD`. The client discards them and closes the connection instead of pooling it, so that they, and the rest of the faulty body, are never taken for the response to the next request (RFC 9112 §6.3). This holds whether they were received with the response or are still held by the TLS layer. The ones arriving after the response was read are found by the check of the pooled connection before its reuse, which then reconnects.

The client has no background thread. Expired idle connections are closed when their origin is requested again, and by a sweep over all origins at most once per `keepAliveTimeout`, after a request. `clearIdleConnections()` closes them all, for instance before a long pause or after the servers were redeployed.

Once a request is written, the client waits for its connection to become readable before reading the response, which takes a round trip at least: a read before the wait would almost always find nothing, a system call wasted per request. Bytes already held by the TLS layer, which do not make the socket readable, are read without waiting.

Over TLS, the connections read ahead like the ones of the server (see [TLS record I/O](../protocols/tls.md#tls-record-io)): a system call reads the header and the body of a record, and what follows them in the socket, instead of two calls per record. What is received right behind a response is then known when it ends: a TLS 1.3 session ticket leaves the connection reusable, other bytes, the beginning of a record or a `close_notify` close it. While the client waits to send the rest of a request, it reads first what the TLS layer already holds, such as an early response, which the socket no longer signals.

The request and response buffers keep the capacity of the largest exchange, so that later requests do not allocate. In a long-running client, call `releaseUnusedMemory()` periodically: it shrinks the buffers gradually, closes expired connections, and drops expired cache entries. See [Long-running clients](../reference/client-configuration.md#long-running-clients).

## HTTP/2

`HttpClientConfig::httpVersion` selects the protocol:

| `HttpVersionMode` | Behavior |
| --- | --- |
| `Auto` (default) | HTTPS negotiates `h2` through ALPN, with an `http/1.1` fallback. Cleartext HTTP uses HTTP/1.1. |
| `Http2` | Requires HTTP/2: ALPN `h2` only over HTTPS, prior knowledge over cleartext HTTP (h2c), through a `CONNECT` tunnel with a [forward proxy](#forward-proxy). |
| `Http1_1` | Never uses HTTP/2. |

The `Connection`, `Keep-Alive` and `Proxy-Connection` headers and trailers of a request only apply to HTTP/1.1: they are not sent over HTTP/2, where they would make the request malformed (RFC 9113 §8.2.2). A response carrying a connection-specific field (one of these, `transfer-encoding`, `upgrade`, or `te` with a value other than `trailers`), in its headers or in its trailers, is malformed as well: the request fails with `HttpClientErrc::malformedResponse`.

A pooled HTTP/2 connection keeps its negotiated settings and HPACK tables across requests. The client is synchronous, so an HTTP/2 connection carries one stream at a time. A failure confined to the stream of a request (malformed or too large response, truncated content coding, stream reset by the server, transfer stopped by a [sink](#streaming-response-bodies)) resets that stream if needed (`PROTOCOL_ERROR` for a malformed response, `CANCEL` otherwise) and keeps the connection pooled: the request fails, but the next ones reuse the connection, and the frames still arriving on the reset stream are discarded.

The request paths are sent without HPACK indexing, as nghttp2 and Chromium do: when they differ in each request (resource identifiers, queries), adding each of them to the dynamic tables would cost both endpoints an insertion and evict the fields that repeat. A client repeating a few paths (polling) can index them with `config.http2.withIndexRequestPath(true)`: a path sent again then takes about one byte instead of its literal (about 20 bytes for `/api/v1/orders/123456/status`), and the server decodes it faster. The benchmark `BM_HpackRequestsWithVaryingPaths` in [hpack_bench.cpp](../../benchmarks/internal/hpack_bench.cpp) compares both settings.

A request is written at once when it fits: its headers, a body of up to 64 KiB and its trailers. A larger body is written by batches of 64 KiB, without copy when it is in memory. The body of a response is received directly in the returned `HttpResponse`, in a single allocation, unless it is decoded, streamed to a sink, larger than 1 MiB, or made of several DATA frames without `content-length`.

A request body is sent under flow control: when the server's credit runs out, the client reads the frames of the server until it grants more, and sends first the frames that these frames call for (`SETTINGS` and `PING` acknowledgements, `WINDOW_UPDATE` for the DATA of a response arriving during the upload), as the credit may wait for them. A server whose `SETTINGS_INITIAL_WINDOW_SIZE` is below 65535 does: the client already sent up to 65535 bytes on the stream, and the server restores the credit once it receives the `SETTINGS` acknowledgement. The client also reads the frames of the server whenever the socket makes the upload wait: a server writing its response before it reads the rest of the body (full duplex) never waits for the end of the upload, and a sink receives its body meanwhile. A response complete before the end of the upload stops it, the stream being reset with `NO_ERROR` (RFC 9113 §8.1), and is returned even when the server closes the connection behind it.

Before reusing a pooled HTTP/2 connection, the client processes the frames received since the last request, without blocking. Harmless frames, such as PING, SETTINGS, WINDOW_UPDATE, or the DATA still arriving on a reset stream, are handled and the connection is reused, even when the last of them is only partly received. GOAWAY (even partly received), a closed connection, or malformed input make the client reconnect before sending any byte of the next request, so that a non-idempotent request is never sent twice.

An idempotent request without body made less than 1 ms after the previous one skips this check, which saves a system call, about 8% of the client CPU of a small `GET` in cleartext and 7% over TLS (loopback). The frames already received are then processed during the request, and if the server was closing the connection or broke the protocol, the request is sent again on a new one, as described in [Connections](#connections).

## HTTPS

The client verifies the server certificate chain and host name by default. Without explicit CA file or directory, it trusts the system store: OpenSSL's default paths and the `SSL_CERT_FILE` and `SSL_CERT_DIR` environment variables, and, when neither variable is set, the usual system bundles such as `/etc/ssl/certs/ca-certificates.crt`. On Windows, it trusts the root certificates of the system certificate store. HTTPS thus works on minimal container images whose OpenSSL lacks its compiled-in CA directory.

```cpp
HttpClientConfig config;
config.withTlsCaFile("/etc/pki/internal-ca.pem")  // trust a private CA
    .withTlsClientCertKeyFile("/run/secrets/client.crt", "/run/secrets/client.key");  // mutual TLS
HttpClient client(config);
```

Version bounds, cipher lists, and in-memory client certificates are listed in the [client configuration reference](../reference/client-configuration.md#forward-proxies-and-tls). Disable `tlsVerifyPeer` only in tests.

A TLS connection is closed after a `close_notify` alert (RFC 8446 §6.1), whatever closes it: the end of its exchange, the pool dropping it, a refused upgrade, the destruction of an `UpgradedConnection` or the end of a [WebSocketClient](../protocols/websocket-client.md) session (`*ConnectionsEndWithCloseNotify` in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp)).

## Redirects

Redirects (`301`, `302`, `303`, `307`, `308`) are followed by default, up to `maxRedirects` (5) per request; the last response is returned when the limit is reached, or when a `3xx` response has no `Location`. Following RFC 9110 and the Fetch Standard, a `303` turns the request into a `GET` (a `HEAD` stays a `HEAD`) without body nor trailers, as does a `301` or `302` answering a `POST`: the other methods through a `301` or `302`, and every method through a `307` or `308`, keep their method and body. A redirect that is not followed (invalid `Location`, downgrade to cleartext) leaves the request unchanged: a received `Location` may hold spaces, tabs and bytes above `0x7F`, which its host cannot, and such a redirect fails with `invalidUrl`. Set `followRedirects = false` to receive the `3xx` responses. A `Location` with a `:` before its first `/`, `?` or `#` is an absolute URL (RFC 3986 §4.2), which fails with `invalidUrl` for another scheme than `http` and `https` (`mailto:`). A relative `Location` is resolved against the URL of the request (RFC 3986 §5.2), also when its query holds a URL (`/login?next=https://...`): a query alone (`?page=2`) replaces its query, the dot segments of a new path are removed (`../b/./c` from `/a/x/y` leads to `/a/b/c`, as `http://host/a/../b` leads to `/b`), and through a cleartext [proxy](#forward-proxy) the target stays an absolute URL, whether the `Location` is relative or absolute. A URL without a path (`http://host?q=1`, in a request or a `Location`) is requested with the path `/` (`/?q=1`), and a relative `Location` answering `OPTIONS *` is resolved against `/`. A `Location` holding only a fragment (`#top`) leads to the same URL.

A redirect never weakens the protection of the request:

- **Credentials stay with their origin.** When the redirect leads to another origin (scheme, host, or port), the `Authorization` and `Cookie` headers are removed from the request, including those coming from `globalHeaders`. Other headers are kept. A redirect within the same origin keeps every header. With [cookies](#cookies) enabled, the cookies of the jar are chosen again for each URL of the chain.
- **No downgrade to cleartext.** A redirect from HTTPS to HTTP is not followed: the `3xx` response is returned, and a warning is logged. A redirect from HTTP to HTTPS is followed.

!!! note
    Only `Authorization` and `Cookie` are recognized as credentials. If an API key travels in another header (`X-Api-Key`...), disable `followRedirects` for requests that carry it and handle the redirects yourself.

## Cookies

Cookies are opt-in. `withCookies()` makes the client store the cookies set by the `Set-Cookie` headers of the responses, those of followed redirects and of retried statuses included, and send them back in the `Cookie` header of the next requests whose URL they match, as browsers do (RFC 6265bis). A login session then carries over redirect chains and the next requests:

```cpp
#include <aeronet/http-client.hpp>

HttpClientConfig config;
config.withCookies();  // at most 3000 cookies, 180 per registrable domain
HttpClient client(config);
const HttpClientResult login = client.post("https://shop.example.com/login", "user=alice", "application/x-www-form-urlencoded");
const HttpClientResult orders = client.get("https://shop.example.com/orders");  // sends the cookies set by the login
```

`withCookies(n)` sets the maximum number of cookies (`cookies.maxCookies`, 0 disables them), and `cookies.maxCookiesPerDomain` the maximum per registrable domain (`example.com` for `www.example.com`). Above a limit, the expired cookies are removed, then the least recently used ones, a tenth of the limit at once. Within a domain, the non-secure cookies go before the `Secure` ones (RFC 6265bis §5.7), so that an `http` URL setting many cookies cannot push out a `Secure` session cookie (`EvictsSecureCookiesOfADomainLast` in [cookie-jar_test.cpp](../../aeronet/client/test/cookie-jar_test.cpp)).

The rules are those of a browser navigating:

- **Matching.** A cookie goes to the host that set it, or, with a `Domain` attribute, to that domain and its subdomains, whatever the port. It goes to the paths under its `Path` (by default, the directory of the URL that set it), until its `Max-Age` or `Expires` (at most 400 days). An expired cookie no longer exists, even before it is removed: set again, it is a new cookie. The cookies with the longest paths come first in the header, then the oldest.
- **Secure cookies.** A `Secure` cookie is only accepted from, and sent to, `https` URLs and loopback hosts (`localhost`, `127.0.0.1`, `::1`), as in browsers. An `http` URL cannot replace or shadow it, and the `__Secure-` and `__Host-` name prefixes are enforced: a `__Host-` cookie needs an explicit `Path=/` attribute (RFC 6265bis §5.7).
- **SameSite.** After a redirect to another site (another scheme or host), `SameSite=Strict` cookies are withheld, and so are `SameSite=Lax` ones unless the method is safe (`GET`, `HEAD`, `OPTIONS`, `TRACE`). A shop behind a waiting room that redirects back to it thus gets its `Lax` cookies, not its `Strict` ones. A cookie without the attribute is sent like `SameSite=None`. A `SameSite=None` cookie must be `Secure`, or it is refused (RFC 6265bis §5.7).
- **Domains.** A `Domain` attribute must match the host and not be a public suffix. The last one wins: an empty one (`Domain=`) makes the cookie host-only. Without the public suffix list, top-level domains (`com`) and country-code second-level domains (`co.uk`, `ne.jp`) are recognized, also as fully qualified names ending with a dot (`com.`), but private suffixes such as `github.io` are not. A host ending with a dot does not share the cookies of the host without it.
- **Cookie header of the request.** A `Cookie` header set on the request, or in `globalHeaders`, is kept, the cookies of the jar being added to it: on the same line over HTTP/1.1, as separate fields over HTTP/2, so that the unchanged cookies of the next requests compress to a few bytes.
- **Response cache.** The cookies sent with a request are part of its [cache](#response-cache) key.

`cookieJar()` gives the `CookieJar` of the client (`<aeronet/cookie-jar.hpp>`, included by `<aeronet/http-client.hpp>`): `setCookie(url, value)` adds a cookie as if `url` had set it (`false` when it refuses it, as the jar would refuse it from a response, and `std::invalid_argument` for a URL that the client refuses), `cookieHeader(url)` tells what a request to `url` would send, without marking the cookies as sent, `forEach()` lists the cookies and `clear()` removes them. `releaseUnusedMemory()` removes the expired ones. The cookies move with the client, but a copy of the client starts without any. They live in memory only.

```cpp
#include <aeronet/http-client.hpp>

#include <string>

HttpClientConfig config;
config.withCookies();
HttpClient client(config);
if (!client.cookieJar().setCookie("https://shop.example.com/", "session=copied-from-a-browser; Secure; HttpOnly")) {
  // refused: malformed, or not acceptable from this URL
}
const std::string sent = client.cookieJar().cookieHeader("https://shop.example.com/cart");  // "session=copied-from-a-browser"
```

## Retries

Beyond the free retry of a stale pooled connection (see [Connections](#connections)), retries are disabled by default. `RetryConfig` enables them, with exponential backoff:

```cpp
#include <chrono>

RetryConfig retry;
retry.maxAttempts = 3;                       // 1 initial try + 2 retries
retry.baseDelay = std::chrono::milliseconds{200};
retry.jitter = 0.2F;                          // spread retries of a fleet of clients
// retry.retryStatuses defaults to 429 and 503; a delta-seconds Retry-After is honored

HttpClientConfig config;
config.withRetry(retry);
HttpClient client(config);
```

A connection failure, an HTTP/2 request refused by the server (see [Connections](#connections)), and a response status listed in `retryStatuses`, are retried. A failure after the request was sent is retried only for idempotent methods, and only when `retryIdempotentAfterSend` is set, because the server may have processed the first request. The backoff sleeps block the calling thread. The [client configuration reference](../reference/client-configuration.md#retries) details every setting.

## Compression

When a codec is compiled in (zlib, zstd, or brotli), the client advertises the codings it can decode in `Accept-Encoding` and decodes compressed responses transparently, `x-gzip` as `gzip` and ignoring the empty elements of a `Content-Encoding` list, as the server does for requests. `withDefaultAcceptEncoding("identity")` disables the advertisement, and `withDecompression(false)` the decoding.

Over HTTP/1.1, a body of a single coding is decoded while the rest of it is received, instead of once received whole, when it comes fast enough for the decoding to matter (about 270 Mb/s): the response is returned earlier, with the same content or error. Tests: `ResponseParserDecompress.DecodesAheadOfTheEndOfTheBody`, `ResponseParserDecompress.DecodingAheadGivesTheSameResult` and `ResponseParserDecompress.SlowBodyIsNotDecodedAhead` in [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp), `HttpClientRawServerTest.BodyIsDecodedWhileItsEndIsAwaited` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp).

### Decoded bodies

A decoded body tells how it was received, for instance to account for the bytes that went over the network. Its `Content-Encoding` header is replaced by two headers, whose names are `http::OriginalEncodingHeaderName` and `http::OriginalEncodedLengthHeaderName` (`<aeronet/http-constants.hpp>`):

| Header | Value |
| --- | --- |
| `x-aeronet-original-encoding` | The removed `Content-Encoding` value: lower-cased, stacked codings as received (`gzip, br`), `identity` included. The line takes the place of the `Content-Encoding` line among the headers. |
| `x-aeronet-original-encoded-length` | The number of body bytes received, before decoding and without the chunked framing. Absent for an empty body. |

```cpp
#include <aeronet/http-client.hpp>
#include <aeronet/http-constants.hpp>

#include <cstddef>
#include <string_view>

HttpClient client;
const HttpClientResult result = client.get("https://example.com/report.json");
if (result) {
  // "gzip" for instance, empty when the body was sent as is
  const std::string_view coding = result->headerValueOrEmpty(http::OriginalEncodingHeaderName);
  // the size of the body sent by the server, in decimal
  const std::string_view receivedBytes = result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName);
  const std::size_t decodedBytes = result->bodyInMemory().size();
}
```

For a body [streamed to a sink](#streaming-response-bodies), the head given to `onHead()` has `x-aeronet-original-encoding`, and `x-aeronet-original-encoded-length` when the size is known in advance: always for a body decoded whole (stacked codings), from the `Content-Length` for a body decoded as it arrives. Without `Content-Length` (a chunked body, or one delimited by the close of the connection), the size is only known at the end: the response returned by `request(request, sink)` has it. Only the final response has these headers: the followed redirects and the retried responses are discarded as usual. A response without content (to `HEAD`, a `204` or a `304`) keeps its `Content-Encoding`, and so do all the responses when decompression is disabled: no header is added then.

Tests: `HttpCodecOriginalEncoding.ContentEncodingLineIsRenamedAndTheEncodedLengthAdded` in [http-codec_test.cpp](../../aeronet/http/test/http-codec_test.cpp), the `ResponseParserDecompress` tests of [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp), `HttpClientSinkE2ETest.DecodedBodyWithoutContentLengthTellsItsSizeAtTheEnd`, `HttpClientSinkE2ETest.OnlyTheFinalResponseTellsItsOriginalEncoding` and `HttpClientSinkE2ETest.Http2DecodedBodiesTellTheirOriginalEncoding` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), and `HttpClientHttp2E2ETest.RedirectToACodedResponseTellsTheFinalCoding` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp).

Request compression is opt-in: `withRequestCompression(Encoding::zstd)` compresses request bodies that are large enough and compress well enough, using the same rules as the server's response compression. A body set with `body(std::string_view)` is compressed by that call ([direct compression](../guides/compression.md#direct-compression)), another one in memory when the request is sent. A request that already has a `Content-Encoding` is sent unchanged. See [Compression](../guides/compression.md) for the codecs and thresholds.

## Response cache

An optional time-based cache returns the stored response of an identical request (same method, URL, headers, and body) for a fixed duration:

```cpp
#include <chrono>

HttpClientConfig config;
config.withCache(std::chrono::seconds{30}).withCacheMaxEntries(256);
HttpClient client(config);
```

`withCache()` alone keeps responses 1 minute, up to 1024 of them; a `maxEntries` of 0 turns the cache off. Only successful (`2xx`) responses to `GET` and `HEAD` are stored by default. This is deliberately not an HTTP cache: `Cache-Control`, `ETag`, `Vary`, and revalidation are ignored. Use it for data whose staleness you choose, such as a key set or a configuration document. `clearResponseCache()` empties it.

## Forward proxy

`withProxy("http://proxy.internal:3128")` sends every request through a cleartext HTTP proxy. A cleartext HTTP request is sent to the proxy with an absolute URL; an HTTPS request first opens a `CONNECT` tunnel to the origin, then performs the TLS handshake with the origin through it. A proxy relays HTTP/1.1 messages, not the frames of an HTTP/2 connection: with `HttpVersionMode::Http2`, a cleartext request goes through a `CONNECT` tunnel too, with its path in origin-form, and the frames that the server sends as soon as the tunnel opens are processed, also when they arrive with the response of the proxy. A proxy allowing `CONNECT` to port 443 only, as the default configuration of Squid does, refuses that tunnel to port 80. The optional second argument is a CA file to trust an intercepting proxy that re-signs the origin certificates, such as mitmproxy. An HTTPS proxy URL, or a malformed one (without a host, with an invalid port, or with an IPv6 address out of brackets), throws `HttpClientException` when the client is built; a proxy that refuses the tunnel yields `proxyError`. Any `2xx` response to the `CONNECT` request opens the tunnel, after the interim `1xx` responses that may precede it (RFC 9110 §15.2); another status, a line that is not a status line as described in [Responses](#responses), or response heads beyond 8 KiB, whatever the reads, yield `proxyError` ([proxy-tunnel_test.cpp](../../aeronet/client/test/proxy-tunnel_test.cpp), and against an RFC 9110 reference [proxy-tunnel_fuzz.cpp](../../fuzz/client/proxy-tunnel_fuzz.cpp)). The absolute URL of a cleartext request writes an IPv6 host in brackets (`http://[::1]:8080/path`), as do its `Host` header and `originKey()` (`ConstructorWithProxyBracketsIpv6Host` in [http-request_test.cpp](../../aeronet/client/test/http-request_test.cpp), any URL in [request-url_fuzz.cpp](../../fuzz/client/request-url_fuzz.cpp)).

## Protocol upgrades

`upgrade()` switches a connection to another protocol (RFC 9110 §7.8), such as WebSocket, which [WebSocketClient](../protocols/websocket-client.md) builds on. `makeUpgradeRequest(url, protocol)` builds a `GET` request with the `Upgrade` and `Connection` headers, to complete with the headers of the protocol; the `ws` and `wss` schemes are accepted, as `http` and `https`. An invalid URL, or a `protocol` that is empty or not a valid header value (a CR or LF would inject header lines), throws `std::invalid_argument`, as does `upgrade()` for a request with a file body or trailers. `upgrade()` sends it on a new connection, never pooled, speaking HTTP/1.1 (over TLS, ALPN only offers `http/1.1`), through a `CONNECT` tunnel with a forward proxy, cleartext origins included. On `101 Switching Protocols`, the connection is handed over:

```cpp
#include <aeronet/http-client.hpp>

#include <utility>

HttpClient client;
HttpRequest request = client.makeUpgradeRequest("http://localhost:2375/containers/app/attach", "tcp");
const HttpUpgradeResult result = client.upgrade(std::move(request));
if (result && result->connection.valid()) {
  // result->connection.transport and .cnx speak the new protocol. Its first bytes, received with the 101 response,
  // are in result->connection.received; TLS may hold more (Transport::hasPendingReadData()).
}
```

Writing on a connection closed by the server fails, without raising `SIGPIPE`, also with `Transport::sendFile()`.

Any other response is read whole and returned as `result->response`, its connection closed. Redirects are not followed, nothing is retried, and the cookies of the jar are sent and stored as for `request()`. A `101` is the final response of an upgrade request only: `request()` keeps treating it as an interim response over HTTP/1.1, and fails with `malformedResponse` over HTTP/2, which has no `101` (RFC 9113 §8.6). `connectTimeout` bounds the name resolution, the TCP connect (the next address of the host is tried when one fails), the proxy tunnel and the TLS handshake each, then `requestTimeout` the request and its response from the end of the TLS handshake (`HttpClientTlsRawServerTest.SlowTlsHandshakeOfAnUpgradeLeavesTheRequestTimeoutToTheExchange` in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp)), with `inactivityTimeout` between their reads and writes. The response is read while the request is written: a refusal sent before the server read all of the request (a `413`) is returned at once, and a `101` sent before its end fails the upgrade with `malformedResponse`, the rest of the request being taken for bytes of the new protocol (`AnswerBeforeTheEndOfTheRequest`). The same handshake runs without blocking in the [non-blocking handshakes](../protocols/websocket-client.md#non-blocking-handshakes) of `WebSocketClient` ([upgrade-handshake_test.cpp](../../aeronet/client/test/upgrade-handshake_test.cpp)).

## Threads and servers

An `HttpClient` is not thread-safe: it owns its connection pool and buffers. Use one client per thread, or protect a shared one with a mutex. A client is cheap to keep: create it once per thread rather than per request, so that its connections are reused.

The clients of several threads can send the same `const HttpRequest` at the same time (see [Sending a request several times](#sending-a-request-several-times)).

A request blocks its thread until it completes. Inside a server, never call the client from a synchronous handler, which would block the event loop and every connection it serves: call it from `deferWork()` in an [async handler](../guides/async-handlers.md#call-another-http-service). A response of the client keeps the `date` header of its server: a handler returning it as its own response removes it first (`headerRemoveLine("date")`), as the server writes its own.

## Telemetry

The client counts retries, redirects, and request compression outcomes (`aeronet.http_requests.*`) through the `TelemetryConfig` of its configuration, exported like the server's metrics (see [Observability](../operations/observability.md)).

## Limitations

- The client is synchronous: one exchange at a time per client, and one stream at a time per HTTP/2 connection. A coroutine API integrated with a server event loop is on the [roadmap](../ROADMAP.md).
- A running request cannot be cancelled from another thread; it ends with its timeouts, or when its `ResponseBodySink` stops it.
- Request bodies are sent from memory or from a file: there is no callback to produce them while they are sent.
- Cookies live in memory only (no import or export of a `cookies.txt` file), and the public suffix list is not used (see [Cookies](#cookies)).
- Only cleartext HTTP proxies are supported, without proxy authentication.
- The trailers of a response are discarded (see [Responses](#responses)).

## Tests

- HTTP/1.1 exchanges, pooling, redirects (and the credentials they drop, the methods they rewrite in `HttpClientE2ETest.RedirectRewritesTheMethodAsTheFetchStandard`, the trailers of a request turned into a `GET` in `HttpClientRawServerTest.RedirectToGetDropsTheTrailers`), retries, cache, timeouts, response buffers, and response body sinks (also over HTTP/2 for content-coded bodies and the `content-length` check), a streamed compression bomb stopped at `maxExpansionRatio` (`HttpClientSinkE2ETest.ExpansionRatioStopsTheDecodingOfAStreamedBomb`), codings on several `Content-Encoding` lines (`HttpClientSinkE2ETest.RepeatedContentEncodingLinesAreDecoded`), the `Upgrade` header of an upgrade request, which `header()` cannot replace (`HttpClientUpgrade.ReservedHeadersOfTheRequestCannotBeReplaced`): [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp). Request building and redirect URL resolution, with the whole head rewritten by an absolute redirect through a cleartext proxy (`HttpRequestTest.ResolveRedirectAbsoluteUrlRewritesTheWholeHead`), the hosts of URLs and redirects (`HttpRequestTest.IsValidUrlMatchesMakeRequest`, `HttpRequestTest.ResolveRedirectRejectsInvalidHosts`), absolute and relative `Location` values (`HttpRequestTest.ResolveRedirectRelativeHoldingASchemeSeparator`, `HttpRequestTest.ResolveRedirectRejectsOtherSchemes`), their dot segments (`HttpRequestTest.ResolveRedirectRemovesDotSegments`, the examples of RFC 3986 §5.4), the forms of `target()` (`HttpRequestTest.TargetSetter*`), the longest target through a proxy (`HttpRequestTest.LongestTargetFitsInAbsoluteForm`), the reserved `Host` header and the allowed `Server` one (`HttpRequestTest.HostHeaderShouldBeReserved`, `HttpRequestTest.ServerHeaderIsAllowed`) and header values written in place (`HttpRequestTest.HeaderInlineAddLine`): [http-request_test.cpp](../../aeronet/client/test/http-request_test.cpp). Each received piece of a coded body delivered whole (`ResponseStreamerTest.EachPieceIsDeliveredWhole`), exact decompression limits of a streamed body (`ResponseStreamerTest.MaxDecompressedBytesBoundary`, `ResponseStreamerTest.MaxExpansionRatioBoundary`), a bomb following decoded data (`ResponseStreamerTest.BombAfterDecodedDataStopsAtTheLimit`), a corrupt body close to `maxDecompressedBytes` (`ResponseStreamerTest.CorruptBodyCloseToTheLimitIsMalformed`): [response-streamer_test.cpp](../../aeronet/client/test/response-streamer_test.cpp). Timeouts of `Duration::max()`: `HttpClientRawServerTest.ExpectContinueWithMaxTimeoutsWaitsForTheAnswer`.
- HTTP/1.1 response parsing, including body framing (`Transfer-Encoding` against `Content-Length`, HTTP/1.0) and connection reuse (bytes received after the end of a response included), body streaming and the failure statuses, the interim responses skipped with their headers (`ResponseParserTest.InterimHeadersAreNotKept`), the lines of `Content-Encoding` gathered in one list (`*RepeatedContentEncodingLines*`), the `Content-Type` and `Content-Length` of a response without content (`ResponseParserTest.BodylessResponseKeepsItsContentTypeAndLength`, `ResponseParserDecompress.HeadResponseKeepsItsCodingAndLength`), the rest of a body of known length (`ResponseParserTest.BufferedBodyRemaining`), and the memory of a response (`SmallResponseTakesASingleAllocation`, `LargeBodyMakesNoRoomInTheHead`): [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp). The chunk-size line syntax, lenient for the client: [chunk-size-line_test.cpp](../../aeronet/objects/test/chunk-size-line_test.cpp). The status line syntax, shared by the response parser, the early responses and the proxy `CONNECT` response: [status-line_test.cpp](../../aeronet/client/test/status-line_test.cpp), and the `ResponseParserTest.ReasonPhrase*` tests. Bytes after the end of a response, over a plain connection (`HttpClientRawServerTest.BytesAfterTheResponseEndAreNotTakenForTheNextResponse` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp)) and left in the TLS layer (`HttpClientTlsRawServerTest.BytesAfterTheResponseEndInItsRecordPreventReuse` in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp)).
- Early responses and `Expect: 100-continue` over HTTP/1.1: the `EarlyRejection`, `EarlySuccess`, `SuccessSentDuringTheUploadIsReadAsItArrives`, `SuccessFailingDuringTheUploadStopsIt`, `RejectionBeforeAReset` and `ExpectContinue` / `ExpectationFailed` tests of `HttpClientRawServerTest`, `HttpClientE2ETest.BodyLargerThanTheServerAcceptsIsRejectedWith413` (an aeronet server with and without lingering close) and `HttpClientE2ETest.ExpectContinueSendsTheBodyAfter100Continue` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), with the write failures after a response (`FileBody*ReturnsTheResponseAlreadyReceived`). Over TLS, `HttpClientTlsRawServerTest.EarlyRejectionStopsTheUpload` and `SuccessSentDuringTheUploadIsReadAsItArrives`, and a server closing without answer, during the upload (`HttpClientTlsSigpipeTest.ServerClosingDuringTheRequestDoesNotRaiseSigpipe`) or while the client awaits `100 Continue` (`HttpClientTlsRawServerTest.CloseWhileAwaitingContinueFailsTheRequestAtOnce`), in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp). Classification of the response bytes received during the upload: `ResponseParserTest.PeekEarlyResponse` in [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp).
- The requests that a pooled connection closed without answering: `HttpClientErrorE2ETest.IdempotentRequestUnansweredOnPooledConnectionIsRetried`, `NonIdempotentRequestUnansweredOnPooledConnectionIsNotRetried` and `IdempotentRequestPartlyAnsweredOnPooledConnectionIsNotRetried` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), over HTTP/2 `HttpClientHttp2TransportTest.PeerResetAndGoAwayAbortCurrentExchange`, `ReadCloseAndWriteReadinessAreReported` and `CloseAfterTheHeadOfTheResponseIsNotUnanswered` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp). The HTTP/2 requests refused by `GOAWAY` or `REFUSED_STREAM`: `HttpClientHttp2E2ETest.RequestRefusedOnPooledConnectionIsSentAgain`, `RequestRefusedOnNewConnectionUsesTheRetryBudget` and `HttpClientHttp2TransportTest.RefusedStreamAfterTheHeadOfTheResponseIsNotRefused` in the same file. The requests made right after another one, on an HTTP/2 connection that the server is closing: `HttpClientHttp2E2ETest.IdempotentRequestMadeAtOnceSkipsTheCheckOfItsConnection`.
- Requests sent several times: unchanged after a redirect, a `417` or a compression (`HttpClientE2ETest.RedirectsLeaveAReusedRequestUnchanged`, `HttpClientRawServerTest.ExpectationFailedLeavesAReusedRequestUnchanged`, `HttpClientCompressionE2E.ReusedRequestWithACapturedBodyIsCompressedInACopy`), and shared by several threads (`HttpClientE2ETest.RequestSharedByTheClientsOfSeveralThreads`), in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), sent without copy (`HttpClientTlsRawServerTest.ReusedRequestIsSentWithoutCopy`) in [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp), and several requests with a compressed body built at the same time (`HttpClientCompressionE2E.RequestsBuiltTogetherKeepTheirOwnBody`, and `RequestsBuiltAtTheSameTimeKeepTheirCompressedBody` and `AppendingToACompressedBodyRestoresIt` in [http-request_test.cpp](../../aeronet/client/test/http-request_test.cpp)).
- Bodies written from the request or from the buffer of the caller: `HttpClientE2ETest.PostAndPutViewLargeBodies` and `Http11KeepAliveOffSplicesConnectionCloseBeforeBody` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), `HttpClientCookiesHttp1Test.CookiesWithBodies` in [http-client-cookies_test.cpp](../../aeronet/client/test/http-client-cookies_test.cpp). Benchmark: [http-client-request_bench.cpp](../../benchmarks/internal/http-client-request_bench.cpp).
- The wait for the response before its first read: `HttpClientE2ETest.Http11FirstReadWaitsForTheResponse` in [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp) and `HttpClientHttp2TransportTest.FirstReadWaitsForTheResponse` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp). The input held by the TLS layer, read before waiting during an upload: `HttpClientE2ETest.ResponseHeldByTheTransportStopsTheUpload` and `HttpClientHttp2TransportTest.StalledWriteProcessesTheFramesHeldByTheTransport`, in the same files.
- Forward proxy, including the status line of the `CONNECT` response, `OPTIONS *` in absolute-form, a redirect to an invalid host (`HttpClientProxyE2ETest.RedirectToAnInvalidHostIsNotFollowed`) and h2c through a tunnel, with the frames received with the response of the proxy (`HttpClientProxyE2ETest.H2c*`): the `HttpClientProxyE2ETest` and `HttpClientProxyTlsE2ETest` tests of [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp).
- Protocol upgrades (`*Upgrade*`: the connection handed over with the bytes received with the `101`, refusals, schemes, invalid protocols, cookies, proxy tunnels): [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp), a TLS connection closed by the server (`UpgradedConnectionClosedByTheServerDoesNotRaiseSigpipe`): [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp), and the `101` in the response parser (`SwitchingProtocolsEndsAnUpgradeRequest`): [http1-response-parser_test.cpp](../../aeronet/client/test/http1-response-parser_test.cpp).
- HTTP/2, including response body sinks, the connection kept after a stream failure, the last frames of a connection that is not kept (`ClosedConnectionDoesNotAcknowledgeTheSettings`, `ClosedConnectionStillResetsItsStream`, `ResponseReceivedWithTheConnectionDoesNotDropTheRequest`), connection-specific response fields (`ConnectionSpecificFieldsAreMalformedResponses`), invalid statuses, an interim response ending its stream and a `101` among them (`MissingAndInvalidStatusAreMalformedResponses`), `DATA` before the head of the final response (`DataBeforeTheFinalHeadIsAMalformedResponse`), misplaced pseudo-header fields and trailers not ending the stream (`PseudoHeaderFieldsAndOpenTrailersAreMalformedResponses`), a response head or trailers that the HPACK decoder rejects, ending the stream or not (`RejectedFieldBlockIsAMalformedOrTooLargeResponse`), an upload stalled on the credit of a server window below 65535 (`UploadStalledOnFlowControlAcknowledgesTheSettings`), a response written before the server reads the upload (`ResponseWrittenBeforeReadingTheUploadIsReadDuringIt`), the end of the input or a frame breaking the protocol while a write waits (`InputEndingOrBreakingTheProtocolStopsAStalledWrite`), the trailers dropped by a `303` (`SeeOtherDropsTheTrailers`), the `content-type` and `content-length` of a response without content (`BodylessResponseKeepsItsContentTypeAndLength`, `HeadHasNoBody`), its `DATA` holding content (`DataOnAResponseWithoutContentIsAMalformedResponse`) and its delivery to a sink, whole even when its `HEADERS` do not end the stream (`SinkGetsResponsesWithoutContentWhole`), the trailers of a response, discarded instead of merged into its headers (`ResponseTrailersAreDiscarded`), the lines of a repeated response field (`RepeatedResponseFieldsKeepTheirLines`) and the single list of a repeated `content-encoding` (`RepeatedContentEncodingIsASingleList`), bodies received whatever the reads and the frame sizes (`ResponseBodyIsReceivedWhateverTheReads`), requests written at once (`RequestIsWrittenAtOnce`) and large uploads by batches (`LargeUploadIsWrittenByBatches`), a response received behind a `GOAWAY` (`ResponseReceivedWithAGoAwayCompletes`) or whose connection fails once it is complete (`ExchangeEndingDuringTheLastWriteDoesNotWaitForMoreInput`): [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp).
- HTTPS, trust stores, mutual TLS, redirects to cleartext, bodies of many TLS records (`BodiesOfManyRecordsAreReadWhole`), and the records received behind a response (`SessionTicketBehindTheResponseKeepsTheConnection`, `RecordsBehindTheResponsePreventReuse`, `BeginningOfARecordBehindTheResponsePreventsReuse`): [http-client-tls-e2e_test.cpp](../../aeronet/client/test/http-client-tls-e2e_test.cpp).
- Configuration and retry policy: [http-client-config_test.cpp](../../aeronet/client/test/http-client-config_test.cpp) and [retry-config_test.cpp](../../aeronet/client/test/retry-config_test.cpp).
- Configuration files: [client-config-loader_test.cpp](../../aeronet/client/test/client-config-loader_test.cpp).
- Response decompression and the default `Accept-Encoding`: [supported-accept-encoding_test.cpp](../../aeronet/objects/test/supported-accept-encoding_test.cpp).
- Cookies: the rules of the jar (parsing, `Expires` dates, domain and path matching, hosts ending with a dot, `Secure` and name prefixes, order, eviction, the root path of `OPTIONS *`) in [cookie-jar_test.cpp](../../aeronet/client/test/cookie-jar_test.cpp), and against a model of the RFC 6265bis store in [cookie-jar_fuzz.cpp](../../fuzz/client/cookie-jar_fuzz.cpp); storage and sending over HTTP/1.1 and HTTP/2, redirect chains across sites, retries, the response cache and the `Cookie` header of the request in [http-client-cookies_test.cpp](../../aeronet/client/test/http-client-cookies_test.cpp); a request through a forward proxy in `HttpClientProxyE2ETest.CookiesUseThePathOfTheAbsoluteFormTarget` of [http-client-core_test.cpp](../../aeronet/client/test/http-client-core_test.cpp). The repeated `Set-Cookie` fields of an HTTP/2 response: `HttpClientHttp2E2ETest.RepeatedSetCookieFieldsStaySeparate` in [http-client-http2-e2e_test.cpp](../../aeronet/client/test/http-client-http2-e2e_test.cpp) and `HpackDecoder.DuplicateSetCookieOfResponsesMergesWithLineFeed` in [hpack_test.cpp](../../aeronet/http2/test/hpack_test.cpp).
