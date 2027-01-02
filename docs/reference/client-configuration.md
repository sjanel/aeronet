# Client configuration

`HttpClientConfig` controls synchronous `HttpClient` behavior. It is available when `AERONET_ENABLE_HTTP_CLIENT=ON`; HTTPS additionally requires OpenSSL and HTTP/2 modes require `AERONET_ENABLE_HTTP2=ON`.

```cpp
using namespace std::chrono_literals;

aeronet::HttpClientConfig config;
config.connectTimeout = 5s;
config.requestTimeout = 20s;
config.withKeepAliveTimeout(25s)
    .withTcpNoDelay(true)
    .withCache(30s)
    .withCacheMaxEntries(256);
```

With Glaze, the configuration can also be loaded from the `client` section of a JSON or YAML file, whose keys are the field names below (and `defaultAcceptEncoding`, `proxyUrl`, `proxyCaFile`, `tlsCaFile`, `tlsCaPath`, `tlsCipherList`, `tlsClientCertFile`, `tlsClientKeyFile`, `tlsClientCertPem`, `tlsClientKeyPem` for the settings set through methods): see [Client configuration files](../modules/json-and-config-files.md#client-configuration-files).

## Exchange, pool, and protocol controls

| Setting | Default | Behavior |
| --- | --- | --- |
| `connectTimeout` | 10 s | TCP connection deadline, including TLS handshake for HTTPS. |
| `requestTimeout` | 30 s | Deadline for one connected request/response exchange, whatever its progress. Must be positive; `std::chrono::milliseconds::max()` for no deadline. |
| `inactivityTimeout` | 60 s | Maximum wait for the connection to send or receive any byte during an exchange. Must be positive; `std::chrono::milliseconds::max()` for no limit. Only effective when shorter than `requestTimeout`, so not with the default one: combined with a large `requestTimeout`, a long download completes as long as data flows, while a stalled one fails fast. See [Timeouts](../modules/http-client.md#timeouts). |
| `maxResponseBytes` | 64 MiB | Maximum headers plus decoded body accepted before the client aborts (`responseTooLarge`). Only bounds the head of a response streamed to a [`ResponseBodySink`](../modules/http-client.md#streaming-response-bodies). |
| `followRedirects`, `maxRedirects` | true, 5 | Follow redirects and bound the chain. |
| `keepAlive` | true | Reuse compatible HTTP connections. When false, each request uses a fresh connection and HTTP/1.1 requests carry `Connection: close` (RFC 9112 §9.6) unless they set their own `Connection` header, so that the server closes first and keeps the `TIME_WAIT` state. |
| `expectContinueTimeout` | 1 s | Over HTTP/1.1, maximum wait for the `100 Continue` of a request with a body and `Expect: 100-continue`, before sending the body anyway. 0 sends the body right after the head, `std::chrono::milliseconds::max()` waits until `requestTimeout`. Must be >= 0. See [Early responses and `Expect: 100-continue`](../modules/http-client.md#early-responses-and-expect-100-continue). |
| `keepAliveTimeout` / `withKeepAliveTimeout()` | 30 s | Maximum age of an idle pooled connection, positive; `std::chrono::milliseconds::max()` disables expiry. Also the period of the automatic sweep of expired idle connections over all origins. |
| `maxIdleConnectionsPerHost` | 8 | Per-origin pool cap. |
| `httpVersion` / `withHttpVersion()` | Auto | `Auto` uses HTTPS ALPN when available and otherwise HTTP/1.1; `Http1_1` disables HTTP/2; `Http2` requires HTTP/2, including prior-knowledge h2c for plaintext. |
| `http2` / `withHttp2Config()` | `Http2Config` defaults | Native HTTP/2 settings and flow-control limits. Server-only settings such as h2c, push, `settingsTimeout`, `pingInterval`, `pingTimeout`, `streamIdleTimeout`, `maxResetStreams` and `mergeUnknownRequestHeaders` do not affect a client; `maxStreamsPerConnection` bounds the streams of a pooled connection, and `indexRequestPath` (off by default) adds the request paths to the HPACK dynamic table, see [HTTP/2](../modules/http-client.md#http2). |
| `tcpNoDelay` / `withTcpNoDelay[Mode]()` | Auto | Request/response traffic normally benefits from Auto/Enabled TCP_NODELAY. |
| `globalHeaders` / `withGlobalHeaders()` / `addGlobalHeader()` | `user-agent: aeronet` | Headers supplied unless a request already provides a value. `withGlobalHeaders()` takes an initializer list, any range or an iterator pair of `http::Header` / `http::HeaderView`, and `addGlobalHeader()` an `http::Header` or `http::HeaderView`. |
| `addTrailerHeader` | true | Add a `Trailer` header to requests that contain trailers. |
| `minCapturedBodySize` / `withMinCapturedBodySize()` | 1 KiB | Fold small captured HTTP/1.1 bodies into the request head buffer. |

## Long-running clients

An idle pooled connection older than `keepAliveTimeout` is closed when its origin is requested again, and by a sweep over all origins that runs at most once per `keepAliveTimeout`, when a request completes. A client talking to many origins (a crawler, a webhook dispatcher) thus does not keep the sockets, TLS sessions and HTTP/2 state of the origins it stopped requesting. The client has no background thread, so nothing is swept while it makes no requests: call `clearIdleConnections()` before a long pause to close every pooled connection.

The request, response and decompression scratch buffers keep the capacity of the largest exchange so far, so that later requests do not allocate again. A single large exchange would thus pin its allocation for the lifetime of the client. `releaseUnusedMemory()` is meant to be called periodically to keep this memory bounded: it shrinks the scratch buffers gradually rather than freeing them (each call at most halves a mostly unused buffer, down to a small floor), so a client that keeps exchanging similar payloads does not reallocate them on every period. It shrinks the buffers of the pooled HTTP/2 connections in the same way, closes the expired idle connections, drops the expired cached responses and removes the expired cookies. Valid pooled connections and fresh cache entries are kept, and responses already returned are not affected. To drop every pooled connection or cached response at once, use `clearIdleConnections()` / `clearResponseCache()`:

```cpp
aeronet::HttpClient client;
// ... in the client's thread, e.g. once per minute between two requests ...
client.releaseUnusedMemory();  // buffers left oversized by a past burst of large downloads shrink over a few calls
```

## Compression and caching

The response decompressor is enabled by default whenever at least one codec is compiled in. If the caller does not set an explicit `Accept-Encoding`, it advertises the decoders actually compiled into the client. Decoded response bodies replace the compressed body, and their `Content-Encoding` header is replaced by `x-aeronet-original-encoding` and `x-aeronet-original-encoded-length` (see [Decoded bodies](../modules/http-client.md#decoded-bodies)). Set `withDefaultAcceptEncoding("identity")` to suppress this advertisement, or `withDecompression(false)` to stop automatic decoding.

`requestCompression` is distinct and opt-in. Call `withRequestCompression(Encoding::zstd)` or `withRequestCompression(true)` to encode outbound bodies that meet its `CompressionConfig::minBytes` and `maxCompressRatio` rules. The client leaves a body unchanged when the request already has `Content-Encoding` or `Transfer-Encoding`; selecting a codec that was not compiled in fails construction. Like for server responses, the `Content-Length` of a compressed request is padded with leading zeroes unless `requestCompression.codec.useLeadingZeroesInContentLength` is `false`: set it when an intermediary may misread them (see [Compression](../guides/compression.md#response-compression)).

The built-in cache is also opt-in:

```cpp
using namespace std::chrono_literals;

aeronet::HttpClientConfig config;
config.withCache(15s)
    .withCacheMaxEntries(512)
    .withCacheMethods(aeronet::http::Method::GET | aeronet::http::Method::HEAD);
```

`withCache()` enables it, with a `refreshPeriod` of 1 minute and 1024 entries unless given. A `maxEntries` of 0, the default of the field, keeps it off: a configuration file enables it with `maxEntries`. `refreshPeriod` must be positive, `std::chrono::milliseconds::max()` never expires an entry. It stores only successful 2xx responses from the selected safe methods (GET, HEAD, and optionally OPTIONS). Entries are keyed by method, URL, headers, body, and the cookies of the jar sent with the request; they do not share different authorization headers or cookies. This is a TTL cache, not an HTTP-cache implementation: it deliberately does not interpret `Cache-Control`, ETags, `Vary`, `Age`, or revalidation. A zero TTL disables it, while `Duration::max()` never expires entries. The cache is owned by one `HttpClient` and follows its single-threaded assumption.

## Cookies

Cookies are opt-in: see [Cookies](../modules/http-client.md#cookies) for the rules of the jar.

| Setting | Default | Behavior |
| --- | --- | --- |
| `cookies.maxCookies` / `withCookies()` | 0 | Maximum number of stored cookies. 0 disables the cookies: the `Set-Cookie` headers are not stored and no `Cookie` header is added. `withCookies()` sets 3000, the number of cookies RFC 6265 §6.1 asks a user agent to hold at least. |
| `cookies.maxCookiesPerDomain` | 180 | Maximum number of cookies per registrable domain (`example.com` for `www.example.com`), the limit of Chrome. Must be > 0 when the cookies are enabled. |

## Retries

`RetryConfig` has two layers. A safe stale pooled connection retry is always performed and consumes no retry budget: before sending the request, after it for an idempotent request that the server closed the connection on without sending any byte of a response, or for any request that an HTTP/2 server refused (`GOAWAY` or `REFUSED_STREAM`, see [Connections](../modules/http-client.md#connections)). Configured retries are disabled by default because `maxAttempts = 1`.

| `RetryConfig` setting | Default | Meaning |
| --- | --- | --- |
| `maxAttempts` | 1 | Total exchange attempts. Values below 1 behave as 1. |
| `baseDelay`, `multiplier`, `maxDelay` | 100 ms, 2.0, 2 s | Capped exponential backoff. |
| `jitter` | 0 | Random scale in `[1 - jitter, 1 + jitter]`; 0 is deterministic. |
| `retryStatuses` | 429, 503 | Responses eligible for a retry when attempts remain. Empty disables status retries. |
| `honorRetryAfter` | true | Respect delta-seconds `Retry-After`, capped by `maxDelay`; HTTP-date is not parsed. |
| `retryIdempotentAfterSend` | false | Permit retry after bytes were sent, only for idempotent methods. This is a deliberate resubmission decision. |

The client is synchronous, so backoff sleeps block the calling thread. Keep post-send retries off unless the operation is truly safe to repeat.

## Forward proxies and TLS

Use `withProxy("http://proxy.example:8080")` to send all traffic through a cleartext HTTP proxy. Plain HTTP uses absolute-form requests; HTTPS uses CONNECT first, then runs the origin TLS handshake through the tunnel. h2c (`Http2` over plain HTTP) uses CONNECT too. A bare `host[:port]` is accepted as an HTTP proxy with default port 80. HTTPS proxy URLs and malformed URLs are rejected. Pass a second argument to `withProxy()` for the CA file of an intercepting/debugging proxy.

With OpenSSL, the client verifies peer certificate chains and hostnames by default. Empty CA file/path settings use OpenSSL's system-default trust paths, including `SSL_CERT_FILE` and `SSL_CERT_DIR` where applicable. When neither environment variable is set, the client also trusts the well-known system CA locations (such as `/etc/ssl/certs/ca-certificates.crt`) or, on Windows, the trusted root CAs of the system certificate store. The server name indication (SNI) is sent for host names only: RFC 6066 forbids IP addresses there, which are still verified against the IP address entries of the server certificate.

| TLS setting | Default | Use |
| --- | --- | --- |
| `tlsVerifyPeer` | true | Verify chain and hostname for HTTPS. Do not disable outside controlled tests. |
| `withTlsCaFile()` / `withTlsCaPath()` | empty | Override trust bundle/file directory. |
| `withTlsMinVersion()` / `withTlsMaxVersion()` | TLS 1.2 / unset | Bound negotiated protocol version. An unset minimum is TLS 1.2. |
| `withTlsCipherList()` | empty | OpenSSL cipher list for TLS 1.2 and below. |
| `withTlsClientCertKeyFile()` | empty | File-based client cert/key for mTLS: the certificate file holds the client certificate, then its intermediate certificates, all sent to the server. |
| `withTlsClientCertKeyMemory()` | empty | In-memory PEM client cert/key for mTLS, same format. The configuration scrubs its copy of the key. |

## Telemetry

`telemetry` is the same `TelemetryConfig` used by the server: set it directly and call `validate()` through client construction. OpenTelemetry must be compiled in for OTLP instrumentation. The [server configuration reference](server-configuration.md#probes-logging-telemetry-and-router-policy) lists its endpoint, sampling, DogStatsD, exporter-header, and histogram controls.

## JavaScript pages

`WebClientConfig` configures a [`WebClient`](../modules/web.md) (with `AERONET_ENABLE_JS=ON`). Its `http` field is the `HttpClientConfig` of the documents and scripts, with the cookies always enabled (the defaults of [Cookies](#cookies) when they are off). The other fields bound what the scripts of a page can do: `std::numeric_limits<T>::max()` means no limit.

| Field | Default | Behavior |
| --- | --- | --- |
| `http` | `HttpClientConfig{}` | The HTTP client of the documents and their scripts. |
| `allowedOrigins` | `[]` | The only origins requested for the pages (documents, scripts, modules, requests of the scripts, redirects), all of them when empty: `https://example.com`, or `https://*.example.com` for its subdomains. A document of another origin fails with `WebErrc::originNotAllowed`. See [Allowed origins](../modules/web.md#allowed-origins). |
| `maxScriptMemory` | 256 MiB | Memory limit of the JavaScript heap of a page, and apart, of the native memory that its scripts make it hold (the DOM content they add, the output of `document.write()`, their timers): an allocation beyond it throws an out of memory error in the script. Must not be 0. Too small a limit for the setup of a page makes `navigate()` throw. |
| `maxScriptStackSize` | 1 MiB | Native stack used by the scripts: a deeper recursion throws a `RangeError`. Must not be 0, and must stay below the free stack of the thread calling `navigate()` and `evaluate()` (1 MiB for the main thread of a Windows executable, unless linked with `/STACK`). Too small a limit for the setup of a page makes `navigate()` throw. |
| `maxScriptBytes` | 32 MiB | Total size of the scripts (inline and external) that a document runs: the next ones are skipped, each reported in `uncaughtErrors()`. 0 runs no script. |
| `maxTimerDelay` | 1 min | Horizon of the virtual clock of the timers: a timer due later than this after the start of its document never runs. Must not be negative. |
| `maxScriptCacheBytes` | 64 MiB | Bytecode of the scripts that the client keeps for its next pages: a script of at least 1 KiB run again (same URL and content) is read back instead of compiled, 15 to 70 times faster. The least recently used scripts are dropped beyond it. 0 keeps none. |
| `maxIntervalRuns` | 100 | Runs of a `setInterval()` callback, after which the interval is cleared. 0 runs none. |
| `maxRequests` | 1000 | Requests made by the scripts of a document (`fetch()`, `XMLHttpRequest`, `navigator.sendBeacon()`, the external scripts that they insert): the next ones fail as network errors. |
| `maxNavigations` | 20 | Navigations started by the pages (location assignments, `<meta http-equiv="refresh">`) in one `navigate()` call, beyond which it fails with `WebErrc::tooManyNavigations`. HTTP redirects are counted by `http.maxRedirects` instead. |
| `addressSpace` | `loopback` | Address space of the application (`loopback`, `local` or `public`): the URL given to `navigate()` reaches only the servers of this address space or of a more public one, else `navigate()` fails with `WebErrc::addressBlocked`. `public` keeps it on the Internet, for URLs given by untrusted users. Whatever its value, the pages and the redirects never reach a server less public than their own: see [Local network access](../modules/web.md#local-network-access). |
| `allowLessPublicRedirects` | false | Lets a redirect lead to a server less public than the one that sent it, as browsers allow, for the single sign-on of an intranet through a public identity provider: the redirects are then only checked against the page, and against `addressSpace` for the URL given to `navigate()`. |

With Glaze, `<aeronet/web-client-config-glaze.hpp>` makes it readable and writable as JSON or YAML, the `http` field being the [client configuration](../modules/json-and-config-files.md#client-configuration-files).
