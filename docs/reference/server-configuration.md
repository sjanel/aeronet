# Server configuration

`HttpServerConfig` is the value object passed to `SingleHttpServer` or `MultiHttpServer`. Build it before construction and keep it in application-owned code; listener binding, thread count, and protocol availability are construction-time choices. Every `with...()` function returns the configuration object, so settings chain naturally.

```cpp
using namespace std::chrono_literals;

aeronet::HttpServerConfig config;
config.withPort(8080)
    .withKeepAliveTimeout(15s)
    .withHeaderReadTimeout(10s)
    .withBodyReadTimeout(30s)
    .withMaxHeaderBytes(16 * 1024)
    .withMaxBodyBytes(32ULL * 1024 * 1024)
    .withMaxOutboundBufferBytes(8ULL * 1024 * 1024)
    .withMaxZerocopyPendingBytes(8ULL * 1024 * 1024)
    .withTcpNoDelayMode(aeronet::TcpNoDelayMode::Auto);
```

`HttpServer` is also named `MultiHttpServer`. `SingleHttpServer` always has one event loop and rejects `nbThreads > 1`; a multi-server uses `SO_REUSEPORT` internally when it starts more than one worker. Use `port = 0` during tests or when the OS should choose a port, then read `server.port()` after construction.

## Listener, lifecycle, and parser limits

| Setting | Default | Purpose |
| --- | --- | --- |
| `nbThreads` / `withNbThreads()` | 0 | Multi-server worker count; 0 selects hardware concurrency (one for `SingleHttpServer`). |
| `port` / `withPort()` | 0 | TCP listener port; 0 selects an ephemeral port. |
| `reusePort` / `withReusePort()` | false | Request `SO_REUSEPORT` for independent listeners. |
| `tcpNoDelay` / `withTcpNoDelay[Mode]()` | Auto | Nagle policy. Auto and Enabled set `TCP_NODELAY` on all the connections, Disabled keeps Nagle's algorithm. See [Settings](../operations/performance.md#settings). |
| `enableKeepAlive` / `withKeepAliveMode()` | true | Allow HTTP/1.1 persistent connections. No effect on HTTP/2 connections, which are [always persistent](../protocols/http2.md#connection-lifetime). |
| `keepAliveTimeout` / `withKeepAliveTimeout()` | 5 s | Idle time after a response before a persistent connection is closed, and before its first request, or between the bytes of a request, keep-alive enabled or not. At least 1 ms. Also closes a connection whose response made no progress for that long (a client that stopped reading it), keep-alive enabled or not: a client reading slowly but steadily is never closed. The open streams of an HTTP/2 connection have their own [`streamIdleTimeout`](../protocols/http2.md#connection-lifetime) instead. Also closes an HTTP/1.1 request whose body stalls, async routes included. WebSocket connections have their own [idle timeout](../protocols/websocket.md#idle-connections). Also bounds the [resolution of a CONNECT target](../protocols/connect.md#name-resolution) (`504` beyond). |
| `maxRequestsPerConnection` | 100,000 | Bound requests served on a persistent connection. |
| `maxCachedConnections` | 10 | Closed connection states kept for reuse, to reduce allocations. Reset at the close, they keep their buffers (halved above 64 KiB), nothing else of the closed connection (its file, TLS session...). See [How a request is served](../operations/performance.md#how-a-request-is-served). |
| `maxAcceptBatchSize` / `withMaxAcceptBatchSize()` | 64 | New accepts handled per event-loop iteration; positive, `std::numeric_limits<uint32_t>::max()` for no limit. |
| `maxHeaderBytes` / `withMaxHeaderBytes()` | 8 KiB | Maximum request line, headers, and terminating CRLFCRLF. A request line alone exceeding it is answered `414 URI Too Long` (the request target is too long), the rest of the head `431`. Also bounds each chunk-size line and the trailers of a chunked request body, and the empty lines received before a request line until it follows them. |
| `maxBodyBytes` / `withMaxBodyBytes()` | 256 MiB | Request body ceiling, as received: without the chunk framing, before its decompression. |
| `headerReadTimeout` / `withHeaderReadTimeout()` | disabled (`std::chrono::milliseconds::max()`) | Deadline to receive a whole HTTP/1.1 request head: from the accept for the first request of a connection (TLS handshake included), from its first byte for the next ones (from the answer of the previous one for a request received with it). Slowloris protection; HTTP/2, WebSocket and tunnel traffic are not concerned. Positive, `std::chrono::milliseconds::max()` disables it. |
| `bodyReadTimeout` / `withBodyReadTimeout()` | disabled (`std::chrono::milliseconds::max()`) | Progress-based deadline while a handler waits for body data. Positive, `std::chrono::milliseconds::max()` disables it. |
| `lingeringCloseTimeout` / `withLingeringCloseTimeout()` | 5 s | Maximum duration of the [lingering close](../guides/server-lifecycle.md#lingering-close) of a connection closed while its client may still be sending (HTTP/1.1 with unread input, HTTP/2 closed by the server); `0` closes it right away. |
| `mergeUnknownRequestHeaders` / `withMergeUnknownRequestHeaders()` | true | Comma-merge repeated unknown headers; use false for stricter custom-header semantics. |
| `traceMethodPolicy` / `withTracePolicy()` | Disabled | `Disabled`, `EnabledPlainAndTLS`, or `EnabledPlainOnly`. |
| `addTrailerHeader` / `withTrailerHeader()` | true | Add HTTP/1.1 `Trailer` listing for buffered responses with trailers. Streaming response headers are already sent before trailer names are known. |

## Event-loop, buffering, and performance controls

| Setting | Default | Purpose |
| --- | --- | --- |
| `maxOutboundBufferBytes` / `withMaxOutboundBufferBytes()` | 4 MiB | Per-connection retained-output cap. HTTP/1.1 refuses the next writes of a [streamed response](../guides/streaming-responses.md#how-it-works) over it and closes the connection once the output is written; a buffered response larger than it is written whole and keeps its [persistent connection](../guides/server-lifecycle.md#connections-and-keep-alive); HTTP/2 [reads its input](../protocols/http2.md#flow-control-and-memory) while its output waits for the socket, pausing once its queued output reaches the cap, which a single response may exceed, and answers `503` to a response larger than the cap, or left too little room by the bytes waiting for the credit of the client. A [CONNECT tunnel](../protocols/connect.md#backpressure) stops reading one side while this many bytes wait for the other, and HTTP/2 [reads files](../protocols/http2.md#flow-control-and-memory) ahead of the socket up to half of it. |
| `maxZerocopyPendingBytes` / `withMaxZerocopyPendingBytes()` | 8 MiB | Response bytes a connection may retain until the completion of their Linux `MSG_ZEROCOPY` sends, each retained buffer counting for at least `zerocopyMinBytes`. Writes beyond it are copied until completions release retained buffers; a single larger response may use zerocopy while less than `zerocopyMinBytes` is retained. See [MSG_ZEROCOPY](../operations/performance.md#msg_zerocopy). |
| `socketSendBufferBytes` / `withSocketSendBufferBytes()` | 0 | Kernel send buffer (`SO_SNDBUF`) of each accepted connection; `0` keeps the system default, which Linux grows as needed (`net.ipv4.tcp_wmem`). A fixed size disables that tuning and bounds the kernel memory a slow reader holds: beyond it, the response waits in the output buffer of the server (`maxOutboundBufferBytes`). Linux doubles the value and caps it to `net.core.wmem_max`. A configuration update applies to the connections accepted after it. |
| `minCapturedBodySize` / `withMinCapturedBodySize()` | 1 KiB | Fixed response bodies below this size are kept with the response head for locality. |
| `inlineFileThresholdBytes` / `withInlineFileThresholdBytes()` | 16 KiB | HTTP/1.x responses with a file (`HttpResponse::file()`, `HttpResponseWriter::file()`) of at most this size read it into the buffer of their head, written with it at once; larger files follow their head with `sendfile()`, as does a file whose bytes would take the output of the connection over `maxOutboundBufferBytes`. At least 64 KiB over TLS without kTLS, which copies the files anyway. `0` never reads a file with its head. See [Settings](../operations/performance.md#settings). |
| `maxFileLoadThreads` / `withMaxFileLoadThreads()` | 4 | Most background threads of each event loop loading in the page cache the files to send that it may not hold (Linux and Windows), and listing the directories of the static file handler, so that the event loop does not wait for the disk. Started on demand, stopped after 10 s without work. `0` reads the files on the event loop. See [Files read from the disk](../operations/performance.md#files-read-from-the-disk). |
| `pollInterval` / `withPollInterval()` | 500 ms | Maximum idle event-loop wait. Lower values improve stop responsiveness but increase wakeups. |
| `pollIntervalMinFactor`, `pollIntervalMaxFactor` / `withPollIntervalFactors()` | 1.0, 1.0 | Adaptive poll bounds relative to `pollInterval`; `0.0, 2.0` permits a saturated spin and idle backoff. |
| `minReadChunkBytes` / `withMinReadChunkBytes()` | 4 KiB | Initial and smallest read size of a connection: doubled after each read filling it (up to 256 KiB, `kMaxReadChunkBytes`), halved after one filling less than a quarter of it. |
| `maxPerEventReadBytes` / `withMaxPerEventReadBytes()` | 128 KiB | Fairness budget per connection event: bytes read plus bytes written while serving them. Raise for few large uploads or downloads; lower for latency across many connections. Each read is at most the read size of the connection (see `minReadChunkBytes`); `std::numeric_limits<uint32_t>::max()` approximates no limit. |
| `zerocopyMode` / `withZerocopyMode()` | Opportunistic | `MSG_ZEROCOPY` policy for the large response writes of plaintext connections (HTTP/1.1 and HTTP/2); Linux-specific. `Opportunistic` skips loopback peers and stops on a connection once the kernel reports copied sends; `Enabled` uses it for every connection. See [MSG_ZEROCOPY](../operations/performance.md#msg_zerocopy). |
| `zerocopyMinBytes` / `withZerocopyMinBytes()` | 128 KiB | Minimum size for `MSG_ZEROCOPY` (cannot be `0`): of a write over HTTP/1.1, of a response body over HTTP/2. |
| `threadPool.maxThreads` / `withThreadPool()` | 512 | Threads of the [pool running `deferWork()`](../guides/async-handlers.md#size-the-thread-pool-and-shed-the-excess-load), shared by the event loops of a `MultiHttpServer`; positive. Started on demand and reused; past it, the work waits for a free thread. A lower value of a configuration update stops the threads beyond it once their work completes. Only with `AERONET_ENABLE_ASYNC_HANDLERS=ON`, like the two fields below. |
| `threadPool.maxQueuedTasks` | no limit (`std::numeric_limits<uint32_t>::max()`) | Work waiting for a thread of the pool. Beyond it, `co_await req.deferWork()` throws `std::system_error` (`std::errc::resource_unavailable_try_again`) without running the work; `0` accepts only the work a thread takes right away. |
| `threadPool.idleThreadTimeout` | 10 s | Time without work after which a thread of the pool stops; `0` stops it once the queue is empty, `std::chrono::milliseconds::max()` keeps it. |
| `globalHeaders` / `withGlobalHeaders()` / `addGlobalHeader()` | `server: aeronet` | Headers added unless the response already supplies that header. Maximum 256 entries, checked by `validate()`. `withGlobalHeaders()` takes an initializer list, any range or an iterator pair of `http::Header` / `http::HeaderView`. The [reserved headers](../guides/responses.md#reserved-headers), `location` and `content-encoding` are rejected by `validate()`. |

## HTTPS redirects and CONNECT

`withHttpsRedirect(port, status)` makes a plaintext listener redirect every request to the equivalent `https://` URL. `port = 0` disables it; 443 is omitted from the generated URL. Allowed statuses are 301, 302, 307, and 308. This is deliberately incompatible with TLS on the same listener. See [HTTP to HTTPS redirect](../protocols/tls.md#http-to-https-redirect).

```cpp
aeronet::HttpServerConfig redirect;
redirect.withPort(80).withHttpsRedirect(443, aeronet::http::StatusCodePermanentRedirect);

aeronet::HttpServerConfig https;
https.withPort(443).withTlsCertKey("/run/tls/tls.crt", "/run/tls/tls.key");
```

HTTP CONNECT tunnelling is fail-closed: its allowlist is empty by default. Set exact hostnames/IP strings in the `connectAllowlist` field, or with `withConnectAllowlist()`, which replaces the previous entries and takes a braced list (`{"api.internal.example", "10.0.0.12"}`), any range of values convertible to `std::string_view`, or an iterator pair (`first, last`). The special single entry `"*"` grants access to all hosts and ports and should be reserved for a deliberately access-controlled proxy. See [CONNECT tunneling](../protocols/connect.md).

## TLS configuration

TLS requires `AERONET_ENABLE_OPENSSL=ON`: without it, `HttpServerConfig` has neither the `tls` field nor the `withTls*()` methods, and a configuration file with a `tls` section is rejected. The convenience server methods enable TLS as needed; advanced fields are on `config.tls`.

| `TLSConfig` setting | Default | Use |
| --- | --- | --- |
| `enabled` | false | Master switch, enabled by certificate/key convenience methods. |
| `withCertFile()` / `withKeyFile()` | empty | PEM certificate chain (the leaf certificate, then its intermediate certificates, all sent to clients) and private-key paths. |
| `withCertPem()` / `withKeyPem()` | empty | In-memory PEM credentials, same format. Exclusive with the file settings: `validate()` rejects a configuration setting both. Encrypted private keys are rejected. |
| `withTlsMinVersion()` / `withTlsMaxVersion()` | TLS 1.2 / unset | Protocol bounds; accepted server strings are `TLS1.2` and `TLS1.3`. TLS 1.2 is enforced when the minimum is not explicitly set. A maximum below the minimum is rejected. |
| `withCipherList()` / `withTlsCipherPolicy()` | empty / Default | OpenSSL TLS 1.2 ciphers or a `Default`, `Modern`, `Compatibility`, or `Legacy` policy. A cipher list requires the `Default` policy. |
| `withTlsAlpnProtocols()` | empty | Ordered ALPN preference list. Use `{ "h2", "http/1.1" }` for TLS HTTP/2; `"h2"` is rejected when HTTP/2 is disabled, `"h2c"` always. |
| `alpnMustMatch` | false | Fail a handshake with no ALPN overlap, including a client offering no protocol at all. |
| `requestClientCert`, `requireClientCert` | false | Request a certificate, or require and verify one for strict mTLS. Requiring implies requesting. |
| `withTlsTrustedClientCert()` | empty | Add a PEM trust anchor/leaf (or a bundle of them) for client-certificate validation. Their names are sent in the certificate request. |
| `handshakeTimeout` | 10 s | Deadline from accept to TLS handshake completion. Positive, `std::chrono::milliseconds::max()` disables it. |
| `idleBufferReleaseDelay` | 1 s | Time without activity after which an established connection releases the read and write buffers of OpenSSL (about 17 KB each) and the one of the files sent without kTLS (up to 128 KiB), allocated again for its next request. Not shorter than `keepAliveTimeout` (or `max()`): never. See [Memory of idle connections](../protocols/tls.md#memory-of-idle-connections). |
| `maxConcurrentHandshakes` | no limit | Concurrent handshake cap; positive, `std::numeric_limits<uint32_t>::max()` (the default) for no limit. |
| `withTlsHandshakeRateLimit()` | 0, 0 | Per-second handshake limit and burst cap. |
| `logHandshake` | false | Log negotiated ALPN, cipher, version, and peer subject. |
| `disableCompression` | true | Keep TLS-level compression off to mitigate CRIME. |
| `ktlsMode` | Disabled | `Disabled`, `Opportunistic`, `Enabled` (warn if inactive), or `Required`; Linux/OpenSSL capability dependent. Only pays off for large files, see [Kernel TLS](../protocols/tls.md#kernel-tls-ktls). |
| `sessionTickets` | disabled, 2 keys, 24 h | Enable ticket rotation, choose lifetime/key slots, or supply static 48-byte keys. Sessions only resume with tickets, accepted for their lifetime. |
| `withTlsSniCertificateFiles/Memory()` | none | Add exact or wildcard SNI certificate mappings. A pattern can only be mapped once. |
| `sniMustMatch` (`withTlsSniMustMatch()`) | false | Fail a handshake sending no server name, or one matching neither an SNI mapping nor a DNS name of the main certificate, instead of serving the main certificate. See [Strict SNI](../protocols/tls.md#strict-sni). |
| `withTlsOcspStapleFile()` | none | Load one successful DER OCSP response into the context cache for the default certificate. No handshake-time fetch is performed. |
| `TLSConfig::withTlsSniOcspStapleFile()` | none | Associate a DER OCSP response with an existing exact or wildcard SNI certificate mapping. |
| `withTlsCrlFile(path, checkAll)` | none, false | Load a PEM/DER CRL for inbound client-certificate verification; `checkAll` checks the full verified chain. |
| `withTlsRevocationCallback()` | none | Apply an application revocation decision after normal verification for each inbound client certificate. |
| `withTlsKeyLogFile()` | none | Append NSS-compatible traffic secrets in debug builds only. Release builds reject this setting. |

CRL and callback settings require `requestClientCert` or `requireClientCert`. OCSP inputs are passive operator-managed caches: refresh them before expiry by replacing the file and posting a config update with `postConfigUpdate()`, which reloads the TLS files changed on disk even at an unchanged path. See [TLS](../protocols/tls.md) for the full lifecycle and security model and [production patterns](../guides/production-configuration.md) for a hardened listener profile.

## HTTP/2 configuration

HTTP/2 requires `AERONET_ENABLE_HTTP2=ON`; `Http2Config::enable` defaults to true. TLS uses ALPN, while cleartext accepts prior-knowledge h2c when `enableH2c` is set. `Upgrade: h2c` requests are always answered over HTTP/1.1 (RFC 9113 §3.1 deprecated that mechanism). See [HTTP/2](../protocols/http2.md) for the protocol behavior and tuning guidance.

| Setting | Default | Meaning |
| --- | --- | --- |
| `enable` | true | Global HTTP/2 switch. |
| `enablePush` | false | Deprecated, no effect: server push is not supported and `SETTINGS_ENABLE_PUSH` is always advertised as 0. Kept so existing code and configuration files still compile and load. |
| `enableH2c` | true | Accept prior-knowledge cleartext HTTP/2 (client sends the connection preface directly). |
| `enableH2cUpgrade` | false | Deprecated, no effect: kept so existing code and configuration files still compile and load. |
| `enablePriority`, `maxPriorityTreeDepth` | true, 256 | Record the priorities of the client on its streams, without changing the order of the responses (their frames are validated either way), and dependency-tree resource cap. |
| `mergeUnknownRequestHeaders` | true | Comma-merge unknown duplicate request headers for HTTP/2. |
| `headerTableSize` | 4096 | `SETTINGS_HEADER_TABLE_SIZE`, the limit of both HPACK dynamic tables of a connection: a dynamic table size update of the peer above it is a `COMPRESSION_ERROR`, and the encoder keeps at most the smaller of it and the value advertised by the peer. A value below 4096 applies to the decoder once the peer acknowledges the `SETTINGS`, and the encoder signals it in its first header block. At most 65536. |
| `maxConcurrentStreams` | 100 | `SETTINGS_MAX_CONCURRENT_STREAMS`. |
| `initialWindowSize` | 1 MiB | Per-stream receive window (`SETTINGS_INITIAL_WINDOW_SIZE`). The RFC 9113 default of 65,535 bytes caps a transfer on one stream to about 64 KiB per round trip. At least 1; a value below 65,535 applies [once the peer has acknowledged it](../protocols/http2.md#flow-control-and-memory). |
| `connectionWindowSize` | 1 MiB | Connection-level receive window. At least 65,535 bytes, the size it starts from on every connection. |
| `maxFrameSize` | 16,384 | Frame payload limit; valid range 16,384 through 16,777,215. |
| `maxHeaderListSize` | 8192 | Decoded header-list ceiling, advertised to the peer and enforced: a larger header block resets its stream with `ENHANCE_YOUR_CALM`, and its fields beyond the limit are not stored while decoded. |
| `settingsTimeout` | 5 s | Server only: deadline for the acknowledgement of the server `SETTINGS`, after which the connection is closed with `SETTINGS_TIMEOUT`. Must be positive, `std::chrono::milliseconds::max()` means no timeout. |
| `pingInterval`, `pingTimeout` | 30 s, 10 s | Server only: PING keepalive. A connection with open streams but no activity (no frame received, no output written) for `pingInterval` is pinged, and closed without acknowledgement within `pingTimeout` of the `PING` or of the last activity after it. Idle connections are not pinged. Must be positive, `std::chrono::milliseconds::max()` means no PING (no timeout for `pingTimeout`). See [Connection lifetime](../protocols/http2.md#connection-lifetime). |
| `streamIdleTimeout` | 60 s | Server only: time a stream may wait for its client without progress. A request body stalled that long is answered `408` and its stream reset with `NO_ERROR`, a response waiting that long for flow-control credit or for the client to read it (each write of its output is progress, and so are the other responses while it only waits for its turn with the credit of the connection) is reset with `CANCEL`. CONNECT tunnels and running handlers are not concerned. Must be positive, `std::chrono::milliseconds::max()` means no timeout. See [Connection lifetime](../protocols/http2.md#connection-lifetime). |
| `maxStreamsPerConnection` | 1000000 | Streams of a connection (at least 1): the last one sends a graceful `GOAWAY`, and the connection is closed once its streams are answered. Also the stream budget of an `HttpClient` connection. |
| `maxResetStreams` | 1000 | Server only: streams of a client ended by a reset (its `RST_STREAM`, or a reset of the server for an error of the client) from which its connection is closed with `ENHANCE_YOUR_CALM`, once they are more than half of the streams it opened (Rapid Reset, CVE-2023-44487; MadeYouReset, CVE-2025-8671). `std::numeric_limits<uint32_t>::max()` means no limit. See [Connection lifetime](../protocols/http2.md#connection-lifetime). |
| `sendContentLengthHeader` | true | Add `content-length` to responses built with `HttpRequestView::makeResponse()`. Optional in HTTP/2; disabling it avoids moving the body when its length changes digit count. |
| `maxStreamPendingBytes` | 4 MiB | Per-stream cap for in-memory response body and trailer bytes waiting on peer flow-control credit. Oversized fixed responses receive 503; overflowing streaming responses are reset with `ENHANCE_YOUR_CALM`. |
| `maxRecycledRequests` | 64 | Server only, at most 255: request objects an event loop keeps from the finished streams of its connections, reused by the next ones with the capacity of their header maps and buffers. Only event loops receiving that many request bodies (or running that many suspended async handlers) at once need more. 0 disables the recycling. |
| `indexRequestPath` | false | Client only: add the `:path` of the requests to the HPACK dynamic table. A path sent again then takes about one byte, but each new path is inserted in the tables of both endpoints and evicts the fields that repeat: enable it for a client repeating a few paths (polling), leave it off, like nghttp2 and Chromium, when the paths differ (resource identifiers, queries). |

## Compression, decompression, and files

| Configuration | Defaults and decisions |
| --- | --- |
| `CompressionConfig` | `minBytes = 1024`, `maxCompressRatio = 0.6`, 32 KiB initial buffer, `Vary: Accept-Encoding` enabled, automatic direct-compression mode, and leading zeroes in the `Content-Length` of bodies compressed when the response is finalized (`useLeadingZeroesInContentLength`: set `false` when a proxy may misread them). Choose `preferredFormats`, per-codec levels, and a content-type allowlist when CPU use needs controlling. Only compiled codecs can be negotiated. See [Compression](../guides/compression.md). |
| `DecompressionConfig` | Enabled by default when a codec is compiled in; `enable = false` passes encoded bodies to handlers unchanged. Decodes the compiled codings with a 128 MiB compressed cap, a 4 GiB decoded cap, a 1000x expansion-ratio cap (both caps must be positive), 32 KiB decoder chunks, and a 16 MiB streaming threshold. See [Compression](../guides/compression.md#request-body-decompression). |
| `StaticFileConfig` | The file handler defaults to ranges and conditional requests enabled, 16 ranges, a 1 MiB assembled multipart-range cap (at most 2 MiB, like the inline file size), 1024 header-cache entries, strong ETags and Last-Modified, 128 KiB inline files, and no directory index/dotfiles. It also accepts custom MIME and directory-renderer callbacks. |

The static-file settings are supplied when creating the static handler, not directly on `HttpServerConfig`. Read [Static files](../guides/static-files.md#configuration) for behavior, examples, and every setting.

## Probes, logging, telemetry, and router policy

| Configuration | Defaults and behavior |
| --- | --- |
| `BuiltinProbesConfig` ([guide](../operations/health-probes.md)) | Disabled; paths `/livez`, `/readyz`, `/startupz`. `dedicatedPort = 0` serves probes on the app listener. A nonzero dedicated port starts an isolated probe loop for `MultiHttpServer`; `livenessStaleThreshold` defaults to 10 seconds and must be positive then. |
| `AccessLogConfig` | Sink `None`, CLF format, no forwarded-for trust. Select `Stdout` or `File`, set `filePath` for the file sink, and set `useForwardedFor` only behind a trusted proxy that sanitizes the header. |
| `TelemetryConfig` | OTLP and DogStatsD both disabled; sample rate 1.0, export interval 10 seconds, timeout 5 seconds. Set endpoint/service name, optional exporter headers, DogStatsD Unix socket/tags/namespace, and explicit finite increasing histogram buckets. OTLP needs the build feature; DogStatsD Unix sockets are Linux-only. |
| `RouterConfig` | Trailing slash policy is `Normalize`; set `Strict` or `Redirect` as required. A route-level CORS policy wins over `withDefaultCorsPolicy()`. |

For serializable properties and their JSON/YAML names, build `aeronet-config-dump` with Glaze and use its emitted output as the baseline. See [Kubernetes](../operations/kubernetes.md) for a ConfigMap example.
