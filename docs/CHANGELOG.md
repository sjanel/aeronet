# CHANGELOG

All notable changes to aeronet are documented in this file.

## Unreleased

### Breaking changes

- **At most 512 `deferWork()` functions run at once per server** (`HttpServerConfig::threadPool.maxThreads`, shared by the event loops of a `MultiHttpServer`): the next ones wait for a free thread. Raise it if more calls block at once, long polling clients for instance. See [Size the thread pool](guides/async-handlers.md#size-the-thread-pool-and-shed-the-excess-load).
- **WebSocket compression follows the handler of a factory, not `WebSocketEndpoint::config`**: `permessage-deflate` is negotiated against the `deflateConfig` of the handler the factory returns, so set `deflateConfig.enabled = false` on it to disable compression (the `101` response then no longer offers the extension). `WithConfigAndCallbacks()` and the other helpers give the same configuration to both. A `WebSocketHandler` constructed with `DeflateNegotiatedParams` ignores them when its `deflateConfig.enabled` is `false`. See [Compression](protocols/websocket.md#compression-permessage-deflate).
- **`WebSocketHandlerFactory` takes the negotiated subprotocol as a second parameter** (`std::string_view`, as written in `supportedProtocols`, empty if none): add it to the factories given to `WebSocketEndpoint::WithFactory()`. See [Upgrade handshake](protocols/websocket.md#upgrade-handshake).
- **`Router::setWebSocket()` throws `std::invalid_argument` for an invalid `WebSocketEndpoint::config`** (a zero `maxMessageSize`, for instance) instead of failing at the first upgrade request. See [Configuration](protocols/websocket.md#configuration).
- **`upgrade::ComputeWebSocketUpgradeResponseSize()` and `upgrade::BuildWebSocketUpgradeResponse()` are no longer public**: `upgrade::AcceptWebSocketUpgrade()` creates the handler and builds the `101` response.
- **`HttpServerConfig::withGlobalHeaders()` no longer throws for more than 256 headers**: `validate()` does, when the server is constructed. It now takes any range (or iterator pair) of `http::Header` or `http::HeaderView` instead of a `std::span<const http::Header>`, as `HttpClientConfig::withGlobalHeaders()` and `addGlobalHeader()` do (the client one never threw). See [Global headers](guides/responses.md#global-headers) and the [client configuration](reference/client-configuration.md).
- **`aeronet::flat_hash_map` is replaced by `aeronet::HashMap`** (`aeronet/hash-map.hpp`, the `HashMap` of amc), also in `TelemetryConfig::HistogramBoundariesMap`: its elements are `std::pair<const K, V>`, iterated in insertion order until an erasure.
- **Web pages: `Element.attributes` is a live list of `Attr` objects**, as in browsers, instead of an array: scripts given to `WebPage::evaluate()` need `Array.from(element.attributes)` before `map()`. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **`B64UrlDecode()` is strict**: it refuses `=` padding, a length of 4n+1 and unused bits that are not zero, so that a byte sequence has a single encoding. See [Security posture](modules/jwt.md#security-posture).
- **Web pages: the `value` and `checked` that the scripts set no longer change the attributes of the controls**, as in browsers: `outerHTML`, `[value=...]`, `[checked]` and `attribute("value")` in C++ keep the initial ones. Read them with `WebPage::evaluate()`, or `:checked` in the selectors of the scripts and in `untilSelector`. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **`Router::setPath()` rejects conflicting parameters that it missed before**: `/users/{id}` and `/users/{name}/posts/{post:[0-9]+}` now throw `std::invalid_argument`, as they already did without the constraint of the last segment. Write the parameter the same way in both. See [Path patterns](guides/routing.md#path-patterns).
- **`ConnectResult` has a single `status`** (`Connected`, `Pending`, `Failed` or `Blocked`) instead of `connectPending`, `failure` and `blocked`, for the direct users of `ConnectTCP()` (`aeronet/tcp-connector.hpp`): replace `failure` with `failed()`. A default constructed one is now a failure.
- **`RedisSlidingWindowRateLimitStore::buildConsumeRequest()` takes the buffer in which it writes the key and the arguments** as last parameter, and `buildRedisKey()` is removed: it is the `key` of that request. See [Rate limiting](guides/middleware.md#rate-limiting).

### New features

- **Web pages: what React and Next.js sites read from the forms**: `options`, `selectedIndex`, `selectedOptions`, `multiple`, `selected` and the `default*` members. Without them, React emptied the pages with a `<select>`. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: other documents and ranges**: `DOMParser`, `document.implementation.createHTMLDocument()`, `document.createRange()` with `createContextualFragment()`, `createNodeIterator()`, `importNode()`, `adoptNode()`, `isEqualNode()`, `getAttributeNode()` and `removeAttributeNode()`. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: prefetches are not sent** (`Purpose` or `Sec-Purpose: prefetch`): they fail at once, and no longer fill the memory of the scripts. `WebClientConfig::maxRequests` only counts the requests sent. See [Requests of the scripts](modules/web.md#requests-of-the-scripts).
- **Web pages: `WebClientConfig::allowedOrigins`** limits the documents, scripts and requests of the pages, with their redirects, to a list of origins (`https://example.com`, `https://*.example.com`). A document of another origin fails with the new `WebErrc::originNotAllowed`. See [Allowed origins](modules/web.md#allowed-origins).
- **HTTP client: a decoded response tells how it was received**: its `Content-Encoding` header, which was dropped, is replaced by `x-aeronet-original-encoding` (the codings) and `x-aeronet-original-encoded-length` (the bytes received before decoding), over HTTP/1.1 and HTTP/2, also in the head given to a `ResponseBodySink`. Nothing changes when decompression is disabled. See [Decoded bodies](modules/http-client.md#decoded-bodies).
- **`ServerStats::zerocopyCompletedSends`**: the `MSG_ZEROCOPY` sends whose completion the kernel reported, copied or not. Once it equals `zerocopySends`, the server retains no response buffer, and `zerocopyCopiedSends` then tells whether the kernel copied them all. See [Measuring](operations/performance.md#measuring).

### Bug fixes

- **Web pages: the `Referer` of an external script or a module follows its redirects**: a script redirected to another origin sent it the full URL of the document instead of its origin, and a redirected module the URL of the document instead of that of the importing module.
- **A connection closing once its response is written no longer stays open for another `keepAliveTimeout`** when its client reads so slowly that the maintenance of the server writes the last bytes.
- **`maxBodyBytes` bounds the body of the requests redirected by `TrailingSlashPolicy::Redirect`** over HTTP/1.1: a client could make the server buffer a body of any size. See [Per-route options](guides/routing.md#per-route-options).
- **An async handler awaiting the body of an HTTP/2 request that has none is answered**: `co_await req.bodyAwaitable()` or `readBodyAsync()` never resumed for a `GET`, and `readBody()` threw. See [HTTP/2 handlers](protocols/http2.md#handlers).
- **The `maxBodyBytes` of a route applies to the body as received over HTTP/2 too**, instead of its decompressed bytes. See [Per-route options](guides/routing.md#per-route-options).
- **A CORS denial replaces a response with trailers** (a short-circuit of the request middleware, for instance) instead of closing the connection without answer, and no longer keeps the `Content-Encoding` of the response it replaces. See [CORS](guides/cors.md).
- **The fields forbidden in trailers are refused over HTTP/2 too** (`authorization`, `content-length`...). See [Chunked bodies and trailers](guides/requests.md#chunked-bodies-and-trailers).
- **A query parameter with an invalid `%` keeps it only**: the valid sequences right behind it are decoded, as by browsers (`%%41` is `%A`).
- **A client can no longer forge log lines with a percent-encoded line break in its path** (`/%0D%0A...`), in the access log and in the errors of the async handlers, nor break the fields of an access log line with a quote: control characters, `"` and `\` are escaped as in a JSON string, also in the messages of the exceptions of the handlers and middleware, which may quote the request. `LogEscaped` does it for the logs of your application. See [Untrusted text](operations/observability.md#untrusted-text).
- **A request middleware that short-circuits is reported to the middleware metrics callback**, with `shortCircuited` set, and by its span: this call had no record, over HTTP/1.1 and HTTP/2. See [Middleware metrics](guides/middleware.md#middleware-metrics).
- **An exception outside a handler no longer stops the server nor leaves a request unanswered**: a failed allocation, or a throwing metrics callback, ended the event loop over HTTP/1.1, and once an async handler resumed, its client waited for a response that never came. Only the connection being served is closed. See [Connections and keep-alive](guides/server-lifecycle.md#connections-and-keep-alive).
- **An async handler is always resumed after `deferWork()`**: when its thread had no memory left to post the completion, the client never got its response and the destructor of the server waited forever. See [Router updates, drain and shutdown](guides/async-handlers.md#router-updates-drain-and-shutdown).
- **Clients rotating their address no longer slow down the server through the rate limiter**: once `maxKeys` clients were tracked, each new one scanned them all under locks (60 us with the default configuration, 0.06 us now). It now replaces idle clients, or the least recently seen one, among a few of its shard. See [Rate limiting](guides/middleware.md#rate-limiting).
- **`RedisSlidingWindowRateLimitStore` no longer mixes up the clients of the threads of a `MultiHttpServer`**, nor corrupts its memory: they built their requests in the same buffer. The callback, called by several threads at once, must still be thread-safe. See [Rate limiting](guides/middleware.md#rate-limiting).
- **A failed allocation in a thread resolving a host name no longer terminates the process**, for a `CONNECT` target as for a `WebSocketClient`. See [Name resolution](protocols/connect.md#name-resolution).
- **Host names resolved in a burst no longer wait for each other** when a resolver thread was idle: a single thread resolved them all, so that one slow DNS answer delayed the other `CONNECT` targets (up to their `504`) and `WebSocketClient::connectAsync()` handshakes. See [Name resolution](protocols/connect.md#name-resolution).
- **A client that keeps sending without reading no longer retains the buffers of its `MSG_ZEROCOPY` responses**, and their locked memory, without limit: its connection is reset once it acknowledged nothing during `keepAliveTimeout`. See [`MSG_ZEROCOPY`](operations/performance.md#msg_zerocopy).
- **A response written with `MSG_ZEROCOPY` no longer sends freed memory** when an allocation needed to keep its buffer fails. See [`MSG_ZEROCOPY`](operations/performance.md#msg_zerocopy).
- **Changing the routes of a running `MultiHttpServer` applies to all its threads**: with `router()`, a single one received the handler, middleware, CORS policy or `Router`, and the others answered `404` or `500`. `postRouterUpdate()` now gives each thread its own copy of the updater. See [Updating routes at runtime](guides/routing.md#updating-routes-at-runtime).
- **Configuring a route through the object returned by `router().setPath()` no longer accesses freed memory** when other routes were registered or removed since. For a removed route, it throws `std::invalid_argument` (logged by a `MultiHttpServer`). See [Updating routes at runtime](guides/routing.md#updating-routes-at-runtime).
- **`SingleHttpServer::router()` no longer blocks the server forever when called from a handler, a middleware or a callback**: the update is applied after it, even if it removes the running handler, and its exception is logged. See [From a handler or a middleware](guides/routing.md#from-a-handler-or-a-middleware).
- **Stopping a `SingleHttpServer` no longer blocks a thread calling `router()` until the next start**: the router updates still queued, the ones of `postRouterUpdate()` included, are applied before the server is stopped. See [Updating routes at runtime](guides/routing.md#updating-routes-at-runtime).
- **`SingleHttpServer::router()` rethrows exceptions that do not derive from `std::exception`**, instead of `std::future_error` (or an assertion failure in Debug). See [Updating routes at runtime](guides/routing.md#updating-routes-at-runtime).
- **Streamed HTTP/1.1 responses no longer take 40 ms over plaintext connections** when they are written in several chunks: under the default `tcpNoDelay` (`Auto`), each waited for the client to acknowledge the first one. Some files larger than `inlineFileThresholdBytes` did as well. `Auto` now sets `TCP_NODELAY` on all the connections. See [Settings](operations/performance.md#settings).
- **A connection closed while the rest of its input waited for its turn no longer makes the event loop read past the end of its connection table** (POSIX).
- **Downloading a large file no longer blocks the other connections of its event loop** when its client reads as fast as the server sends: up to 25 ms with files of 20 MB read from the disk. The other connections are served after each MiB. See [How a request is served](operations/performance.md#how-a-request-is-served).
- **On Windows, a client that stops reading a file no longer blocks the other connections of its event loop**, nor `stop()`, for as long as it stays connected: over plaintext HTTP/1.1, `TransmitFile` waited for it. The file uploads of the HTTP client now honor their timeouts, and stop at an early response. See [How a request is served](operations/performance.md#how-a-request-is-served).
- **On Windows, the kernel no longer holds whole responses for a slow client**: it took them at once, whatever their size, instead of leaving them in the output of the connection, and the `PING` acknowledgements and flow-control credit of HTTP/2 waited behind megabytes of output. It now takes at most 3 MiB (over loopback). See [How a request is served](operations/performance.md#how-a-request-is-served).
- **A half-closed `CONNECT` tunnel no longer keeps its event loop busy**: once its client or its target ended its side, it took a whole core until it closed, which it never did on Windows, or on any platform when the client had left and the target stayed idle. See [HTTP/1.1 tunnels](protocols/connect.md#http11-tunnels).
- **The end of a download through a `CONNECT` tunnel is no longer lost** when the client reads slowly and the target closes its connection: the tunnel closed before the last bytes of the target were written if the client had ended its side (HTTP/1.1, without any error), or still sent some bytes (HTTP/1.1 and HTTP/2). Over HTTP/1.1, these bytes wait for `keepAliveTimeout` at most when the client stops reading. See [HTTP/1.1 tunnels](protocols/connect.md#http11-tunnels).
- **On Windows, a client no longer keeps its event loop busy while the server does not read its connection**: over HTTP/1.1, another request, or the end of the connection, received while an async handler ran or a slow client read its response took a whole core until then. See [Many idle connections on Windows](operations/performance.md#many-idle-connections-on-windows).
- **On Windows, a client sending urgent data (`MSG_OOB`) no longer keeps its event loop busy**: a single byte took a whole core until the connection was closed. See [Many idle connections on Windows](operations/performance.md#many-idle-connections-on-windows).
- **Route parameter parsing and conflict checks agree on `:` and `}}`, and routes with `{n}` quantifiers or escaped braces can share methods and child paths**: a `:` after a closing `}` (in the same segment or a later one) no longer misleads wildcard conflict checks, escaped `}}` before `:` is scanned consistently between validation and insertion, and registering another method, a child or a sibling route next to a path such as `/num/{two:[0-9]{2}}`, `/api/{id}{{literal` or `/api/{{version}}/{id}` reuses its nodes instead of throwing a conflict or routing requests to the wrong handler (or none). See [Path patterns](guides/routing.md#path-patterns).
- **A final `*` wildcard and a literal `*` no longer take each other's place**: registering `/files/*` after `/files/*/{id}` (or `/files/*x/{id}`) bound it to the literal path `/files/*` only, so `/files/a.txt` was not routed, and a segment ending with a literal `*` (`/files/{id}/f*` next to `/files/{id}/fa`) matched any suffix, like a wildcard. See [Path patterns](guides/routing.md#path-patterns).
- **A wildcard only matches from a `/`**: `/admin/*` also served `/administrator` and `/admin.bak`. See [Path patterns](guides/routing.md#path-patterns).
- **Copying a `Router` no longer reads freed memory** when it has a constrained parameter (`{id:[0-9]+}`) in a path that was a temporary string, as in a route group. `MultiHttpServer` copies its router for each of its threads.
- **Moving an `HttpClient` or a stopped `SingleHttpServer` that decoded a brotli body no longer accesses freed memory** once the moved-from object is destroyed.
- **A path that a more specific route only matches in part reaches the next matching route**: with `/api/users/{id}`, `/api/uploads/{id}` and `/api/{resource}/{id}`, `/api/urls/5` gave `404`. See [Matching order](guides/routing.md#matching-order).
- **A parameter followed by a literal can contain it**: `/api/{resource}s/{id}` did not match `/api/users/5`. See [Path patterns](guides/routing.md#path-patterns).
- **A segment starting with a constrained parameter takes precedence over an unconstrained one**, whatever the registration order: `/{id:[0-9]+}-x` over `/{name}`. See [Matching order](guides/routing.md#matching-order).
- **`/users/{id}/*` also matches `/users/5`**, as `/files/*` matches `/files`. See [Path patterns](guides/routing.md#path-patterns).
- **Wildcard routes no longer depend on the registration order**: `/users/{id}/*` registered after `/users/{id}`, `/*` registered before `/users/{id}`, or `/api/*` registered for `POST` after `GET /api/*` and `/api/users/{id}` could give `404` or `405`. See [Path patterns](guides/routing.md#path-patterns).
- **Streaming body compression preserves compressed bytes across small buffer growths and keeps room for captured trailers**: growing a `<= 1024`-byte buffer during streaming compression copied only the uncompressed prefix (corrupting the compressed output when `initialCompressionBufferLimit` was small), and the initial streaming output budget counted the bytes reserved for captured trailers, which could overflow the buffer when copying the trailers after the compressed body. See [Response compression](guides/compression.md#response-compression).
- **A `setPath()` that throws registers none of its methods**: a handler of another kind on one of several methods, or a copy that throws, left the previous methods registered, without the middleware, CORS policy and limits of their route group. See [Registering routes](guides/routing.md#registering-routes).
- **A handler whose copy throws no longer crashes nor leaks**, in `setPath()` for several methods and in the copies of a `Router` (made by `MultiHttpServer` for each of its threads): its method kept the mark of a handler that was never built, destroyed later, a copy assignment could destroy a handler twice or as another kind, and a copy constructor leaked the handlers already copied. The exception (`std::bad_alloc` of a `std::function` with large captures, for instance) now propagates. See [Registering routes](guides/routing.md#registering-routes).
- **Web pages: a `?` or `#` in the value of a URL setter stays in its component**, as in browsers (`URL` and `location`): `pathname = 'a?b'` gives the path `/a%3Fb`, not a query. `host` and `hostname` ignore an empty host and a value with user information, `pathname` a URL without hierarchical path (`mailto:`). See [Navigations](modules/web.md#navigations).
- **Web pages: base URL as in browsers**: a `<base>` inserted or changed by a script (`document.write()`, DOM), or in C++ through `WebPage::document()`, is used, a `<meta http-equiv="refresh">` without URL reloads the page and is not followed (with a `<base href>` or a fragment), and `import()` in a script of the document resolves against the base URL that the document had when the script was prepared. See [Navigations](modules/web.md#navigations).
- **Web pages: `document.title = ...` adds the missing `<title>`** and ignores the `<title>` of an inline SVG, its getter only strips ASCII whitespace, and `String(element.dataset)` and `element.dataset.hasOwnProperty()` no longer throw, as in browsers. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: an event can be dispatched again after `stopPropagation()`**, as in browsers, `dispatchEvent()` of an event being dispatched throws `InvalidStateError`, and `isTrusted` is `false` once a script dispatches the event. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: `addEventListener()` honors its `signal` option**: aborting it removes the listener, as in browsers. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: `stopImmediatePropagation()` in an `abort` listener no longer prevents the cancellation** of a `fetch()` nor of the signals of `AbortSignal.any()`. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: a redirected request is no longer preflighted for headers that the redirect removed** (`Authorization` to another origin, `Content-Type` of a `POST` turned into a `GET`): servers refusing that preflight failed the request. See [Requests of the scripts](modules/web.md#requests-of-the-scripts).
- **Web pages: a script that replaces the data of a text node or a comment no longer writes one byte past its buffer** (`data`, `nodeValue`, `textContent`) when the new data has exactly the size of the buffer: it corrupted the memory of the document. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: setting the `src` of an inserted script beyond `maxScriptMemory` fails with an out of memory error** instead of an assertion failure. See [How a page loads](modules/web.md#how-a-page-loads).
- **Web pages: `localStorage.name = value` stores an item**, as in browsers, as do reading, deleting and listing the items as properties of `localStorage` and `sessionStorage`. See [Cookies and storage](modules/web.md#cookies-and-storage).
- **Web pages: `getElementsByClassName()` with many names, and insertions with many `<script>` elements created by the scripts, no longer take quadratic time** past the timeout of the page. See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **Web pages: reusing a timer ID after wraparound no longer runs its new timer early** when the old timer was cleared. See [Timers](modules/web.md#timers).
- **Web pages: `type` of an input or a button is its keyword**, as in browsers: `"Checkbox"` is `"checkbox"` and an unknown value is the default (`"text"`, `"submit"`). See [What the scripts can use](modules/web.md#what-the-scripts-can-use).
- **h2c: the HTTP/2 connection preface is only looked for at the start of a cleartext connection** (RFC 9113 §3.3): received in a read of its own after HTTP/1.1 requests, or after an empty line, it switched the connection to HTTP/2, whereas in the same read as the request before it, it was answered as an HTTP/1.1 request. With a `maxPerEventReadBytes` smaller than the preface, its beginning was answered as an HTTP/1.1 request. See [How a connection becomes HTTP/2](protocols/http2.md#how-a-connection-becomes-http2).
- **HTTP/2: streamed responses longer than 4 MiB are no longer reset** with `ENHANCE_YOUR_CALM` when the client gives enough credit and reads them: their frames are written while the handler runs, as over HTTP/1.1, instead of piling up until it returned. A `writeBody()` above the credit of the client sends what the credit allows, only the rest counting toward `maxStreamPendingBytes`. See [How it works](guides/streaming-responses.md#how-it-works).
- **HTTP/2: requests received together no longer wait for the client to send something else** when their responses reach `maxOutboundBufferBytes` and the socket takes them at once: the requests (and the other frames) behind them were left unprocessed in memory. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **HTTP/2: many responses requested at once are no longer answered `503`** when they exceed `maxOutboundBufferBytes` (4 MiB by default) only once added up and the credit of the client covers them: 59 of 100 responses of 100 KB were, although the client read them. The requests now wait until the client has read enough. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **A client half-closing its connection right after many requests gets all their responses**, over HTTP/1.1 and HTTP/2: the end of its input could be read, closing the connection, before the requests already received were served, once their responses reached `maxPerEventReadBytes` (or `maxOutboundBufferBytes` over HTTP/2). Over HTTP/2, so do the requests whose `deferWork()` still runs: their responses were lost. See [Connections and keep-alive](guides/server-lifecycle.md#connections-and-keep-alive).
- **HTTP/2: a `:path` that does not start with `/` is answered `400`**, as over HTTP/1.1 (except `OPTIONS *`). `admin/x` or `GET *` reached the middleware and the default or `/*` handlers as is, which could bypass a check such as `path().starts_with("/admin")`. See [Request validation](protocols/http2.md#request-validation).
- **HTTP/2: a request whose `host` field names another host than its `:authority` is answered `400`**, as RFC 9113 §8.3.1 recommends: handlers saw two different hosts. See [Request validation](protocols/http2.md#request-validation).
- **HTTP/2: `Expect: 100-continue` is answered**, as over HTTP/1.1: with `100 Continue`, or right away when the final status is known from the head (`404`, `405`, `413`, a CORS denial, a request middleware answering, which then runs before the body is received). It was ignored: a client waiting for it got a `408` after `streamIdleTimeout`. See [Expectations](guides/requests.md#expectations).
- **HTTP/2: the `406`, the errors of the request body decompression and the CONNECT requests are in the access log, the metrics callback, the HTTP/2 stream metrics and the server statistics**, as over HTTP/1.1. See [Request metrics callback](operations/observability.md#request-metrics-callback).
- **The HTTPS redirect of `CONNECT` and `OPTIONS *` has a valid `Location`**: their target, not a path, was appended to the host (`https://example.com:8443example.com:443` for a CONNECT over HTTP/1.1). See [HTTP to HTTPS redirect](protocols/tls.md#http-to-https-redirect).
- **`keepAliveTimeout` closes idle HTTP/1.1 connections with `enableKeepAlive` set to `false` too**: a connection that did not send its request, or stalled in its head or body, was kept forever (the read timeouts are disabled by default), as were the idle connections of a configuration update disabling keep-alive, and a drain without deadline never ended. See [Connections and keep-alive](guides/server-lifecycle.md#connections-and-keep-alive).
- **`lingeringCloseTimeout` and the HTTP/2 `streamIdleTimeout` no longer count the time spent by the handlers**: after a synchronous handler slower than them, the connection closed at once, which could reset it before its client read the end of the response, and an HTTP/2 response waiting for credit was reset with `CANCEL`. See [Lingering close](guides/server-lifecycle.md#lingering-close) and [Connection lifetime](protocols/http2.md#connection-lifetime).
- **A `CONNECT` request served right after a slow synchronous handler has the whole `keepAliveTimeout` to resolve its target**: it was answered `504` at once if the handler took longer than that. See [Name resolution](protocols/connect.md#name-resolution).
- **`headerReadTimeout` and `bodyReadTimeout` no longer count the handler of the previous pipelined request**: a request received in part behind a slow one was answered `408` at once. See [Limits and timeouts](guides/requests.md#limits-and-timeouts).
- **`headerReadTimeout` and the TLS `handshakeTimeout` start at the accept**, not before the handlers that delayed it: a client connecting while a handler ran for longer than them was answered `408`, or closed, at once. See [Limits and timeouts](guides/requests.md#limits-and-timeouts).
- **The duration of a request in the access log and the metrics callback covers its handler**, over HTTP/1.1 and HTTP/2: it was `0` for a request received in one read and answered by a synchronous handler, however slow. See [Request metrics callback](operations/observability.md#request-metrics-callback).
- **The access log and the metrics callback tell the size of the response body** (`bytesOut`), over HTTP/1.1 and HTTP/2: it was always `0`. See [Request metrics callback](operations/observability.md#request-metrics-callback).
- **HTTP/1.1 errors answered by the server are in the access log and the metrics callback** once the request head is parsed (`400`, `408`, `413`, `417`, `501`...), as over HTTP/2. See [Request metrics callback](operations/observability.md#request-metrics-callback).
- **WebSocket client: the frames sent no longer stay in memory while some output waits**: their written bytes were only freed once the output was empty, so a client pacing its sends on `bufferedAmount()` kept everything it sent. See [Sending messages](protocols/websocket-client.md#sending-messages).
- **WebSocket: a frame larger than what its message may hold fails at its header**: `maxMessageSize` was only checked once the frame was received, so a peer could make a server or a client buffer up to `maxFrameSize` (16 MiB by default) per connection. See [Configuration](protocols/websocket.md#configuration).
- **WebSocket: the output no longer keeps the memory of the largest message sent**: a server sending a large message to many connections kept that much memory per connection. The smaller frames after it, automatic pings included, now halve it down to 64 KiB, while a series of large messages keeps it. See [Sending messages](protocols/websocket.md#sending-messages).
- **WebSocket client: `receive()` holds at most about two reads worth of messages**: all the messages of a read were kept, so a server sending compressed messages could make the client hold about 1000 times a read. Its receive buffers are also halved after a large message. See [Pulling messages with receive()](protocols/websocket-client.md#pulling-messages-with-receive).
- **WebSocket: a connection closed after a failure or a `closeTimeout` lingers**, so that a peer still sending does not reset it before reading the Close frame, and `closeTimeout` also bounds the write of the Close frame answering the peer's: a peer that stopped reading kept its connection open forever without `idleTimeout`. See [Closing connections](protocols/websocket.md#closing-connections).
- **HTTP client: a body delimited by the close of the connection fails with `connectionClosed` when a reset ends it, or over TLS a close without `close_notify`** (RFC 9112 §8, §9.8): this possibly cut body was returned as complete, also by `upgrade()` for the body of a refusal. See [Connections](modules/http-client.md#connections).
- **HTTP and WebSocket clients: TLS connections are closed after a `close_notify` alert** (RFC 8446 §6.1): servers saw a truncated stream, which aeronet logged as an error. A server now logs such a close, and a TCP probe of its TLS port, at debug level. See [HTTPS](modules/http-client.md#https).
- **HTTP client: a relative redirect `Location` holding `://` is followed** (`/login?next=https://...`): it failed with `invalidUrl`. A `Location` of another scheme (`mailto:`) fails with `invalidUrl` instead of being followed as a relative path. See [Redirects](modules/http-client.md#redirects).
- **HTTP client: a redirect turning a request with trailers into a `GET` drops them with its body** (`303`, or `301` / `302` of a `POST`): `request()` threw `std::logic_error`. See [Redirects](modules/http-client.md#redirects).
- **HTTP client: a response to `HEAD`, a `204` or a `304` keeps its `Content-Type` and `Content-Length`** (HTTP/1.1 and HTTP/2), which describe the content that a `GET` would receive: they were dropped. See [Responses](modules/http-client.md#responses).
- **GCC no longer warns about `RawChars::append()` of a small buffer** whose size is only known at runtime, the result of `std::to_chars()` in a `char[11]` for instance: with optimizations, the copies for larger sizes of `aeronet/memory-utils.hpp`, never taken, gave false `-Warray-bounds`, `-Wstringop-overflow` or `-Wstringop-overread` warnings.
- **Clang builds with OpenTelemetry link with a protobuf built by GCC** (Fedora's, for instance): `libaeronet_objects` called a template overload of `UnknownFieldSet::AddLengthDelimited()` that clang 19 and later mangle differently from GCC, which left an undefined symbol.
- **HTTP client: a request with `Connection: close` no longer leaves its HTTP/1.1 connection in the pool** (RFC 9112 §9.6): the next request reused it when the server kept it open. See [Connections](modules/http-client.md#connections).
- **HTTP client: a `301` or `302` turns only a `POST` into a `GET`, and a `303` keeps a `HEAD`** (RFC 9110 §15.4, Fetch Standard): a `PUT`, `PATCH` or `DELETE` was sent to the new URL as a `GET` without its body, and a `HEAD` as a `GET`. See [Redirects](modules/http-client.md#redirects).
- **HTTP client: the dot segments of a redirect `Location` are removed** (RFC 3986 §5.2.4): `../b/./c` from `/a/x/y` requested `/a/x/../b/./c` instead of `/a/b/c`. See [Redirects](modules/http-client.md#redirects).
- **HTTP client: a `Retry-After` longer than `maxDelay` waits `maxDelay`** (also for the WebSocket client): the cap was rounded down to whole seconds, so a `maxDelay` below one second retried at once. A value beyond 64 bits waits `maxDelay` too, instead of the computed backoff. See [Retries](modules/http-client.md#retries).
- **HTTP client: a `2xx` response sent during the upload of the request body is read as it arrives** (HTTP/1.1): a server sending it while reading the body, such as an echo, waited for the client to read it, and the request failed with `timeout`. A sink receives its body during the upload. See [Early responses](modules/http-client.md#early-responses-and-expect-100-continue).
- **HTTP client: an HTTP/2 response with `DATA` before its final head fails with `malformedResponse`** (RFC 9113 §8.1): `DATA` without any `HEADERS` was returned as a `200` response with that body, and `DATA` after an interim response, such as a `103`, was put in front of the body of the final response. See [Error model](modules/http-client.md#error-model).
- **HTTP client: an HTTP/2 response sent during the upload of the request body is read as it arrives**: a server writing a response larger than the socket buffers before it reads the rest of the body waited for the client to read it, while the client waited for the server to read the body, and the request failed with `timeout`. A sink receives its body during the upload. See [HTTP/2](modules/http-client.md#http2).
- **h2c: a response to a request with a large body no longer waits up to 40 ms** for a delayed acknowledgment of the client: the default `tcpNoDelay` (`Auto`) now sets `TCP_NODELAY` on cleartext HTTP/2 connections too. Cleartext HTTP/1.1 ones are unchanged. See [Settings](operations/performance.md#settings).
- **HTTP client: a complete HTTP/2 response is returned when the server closes the connection behind it**, without reading the rest of the request body (RFC 9113 §8.1): the request failed with `connectionClosed` or `writeError`. See [HTTP/2](modules/http-client.md#http2).
- **HTTP client: h2c through a forward proxy goes through a `CONNECT` tunnel** (`HttpVersionMode::Http2` and an `http` URL): the client sent the HTTP/2 connection preface to the proxy, with an absolute URL as `:path`, and every request failed. See [Forward proxy](modules/http-client.md#forward-proxy).
- **HTTP client: an HTTP/2 response to `HEAD`, a `204` or a `304` with `DATA` holding content fails with `malformedResponse`** (RFC 9113 §8.1.1): the `DATA` became its body, next to the received `content-type` and `content-length`, which then appeared twice. A sink receives such a response whole also when its `HEADERS` do not end the stream: it was then announced with an unknown size and `application/octet-stream`, and its `content-encoding` taken for the coding of a body, removed or failing the request when the client cannot decode it. See [Error model](modules/http-client.md#error-model).
- **HTTP client: the trailers of an HTTP/2 response are discarded**, as over HTTP/1.1 (RFC 9110 §6.5.2): they were added to its headers, where a `content-type` trailer replaced the one of the body, a `content-encoding` one made the request fail with `malformedResponse` (decoding a plain body), and `set-cookie` or `location` ones reached the cookie jar and the redirects (a `3xx` followed a `location` received in its trailers only). See [Responses](modules/http-client.md#responses).
- **HTTP client: an HTTP/2 response with a `101` status fails with `malformedResponse`** (RFC 9113 §8.6, HTTP/2 has no `101`): it was skipped as an interim response, and the final response following it returned. See [Error model](modules/http-client.md#error-model).
- **HTTP client: a header repeated in an HTTP/2 response keeps each of its lines**, as over HTTP/1.1: the lines were merged by the rules of the requests a server receives, so that a repeated `content-type` (the last valid one now describes the body), or a header that is a singleton in a request, such as `content-md5`, failed the request with `malformedResponse`, as did any repeated unknown header, such as `link`, with `http2.mergeUnknownRequestHeaders` off; the other ones were joined in a single line. See [Responses](modules/http-client.md#responses).
- **TLS session tickets resume on any worker of a `MultiHttpServer`**: without static keys, the first worker had its own ticket keys until a restart, so half of the resumptions failed with 2 workers. See [Session tickets](protocols/tls.md#session-tickets).
- **`postConfigUpdate()` applies the session ticket settings to all the workers of a running `MultiHttpServer`**: tickets it enabled only resumed on the worker that issued them, and a changed `lifetime` or `maxKeys`, or removed static keys, left the previous keys in use. See [Hot reload](protocols/tls.md#hot-reload-and-failure-behavior).
- **A very long `sessionTickets.lifetime` no longer overflows**: from 292 years (68 on Windows), the ticket keys could be rotated at each ticket, or all the handshakes fail, depending on the OpenSSL version. `std::chrono::seconds::max()` never rotates the keys. See [Session tickets](protocols/tls.md#session-tickets).
- **A WebSocket client `retry.maxDelay` or a telemetry `exportInterval` over 292 years no longer overflows**, `std::chrono::milliseconds::max()` included: any session restarted the reconnection attempts, so `maxAttempts` never stopped them, each flush exported the ended spans, and the metrics were exported in a loop, or never with an `exportTimeout` as long. See [Reconnection](protocols/websocket-client.md#reconnection).
- **The destruction of a server or client with OpenTelemetry waits at most 10 s for the SDK to confirm its last metrics export**: in rare cases, it waited for a whole `exportInterval`. See [OpenTelemetry](operations/observability.md#opentelemetry-and-dogstatsd).
- **The last OpenTelemetry metrics are exported at the destruction of a server or client with opentelemetry-cpp before 1.29** (1.25 from vcpkg or 1.24 from Conan, for instance): the ones recorded since the last periodic export were lost. See [OpenTelemetry](operations/observability.md#opentelemetry-and-dogstatsd).
- **JWT: a token that fails to decode returns no claims**: `tryDecode()` left the issuer, subject, audiences and dates of an expired token, for instance, in the invalid `DecodedJwt`. See [Error model](modules/jwt.md#error-model).
- **JWT: assigning over an RSA, EC or Ed25519 `JwtKey` no longer leaks the previous key**, when an application rotates a key held in a member for instance.
- **JWT: a `JwtKey` overwrites its copy of an HMAC secret before releasing it**: the secret stayed readable in freed memory. See [Security posture](modules/jwt.md#security-posture).
- **Copies of a `File` are closed on exec** (Linux, macOS), as the original: the programs started by the process no longer inherit the descriptors of the files being served.
- **A `close()` interrupted by a signal is no longer retried**: Linux and macOS release the file descriptor before reporting `EINTR`, so the second `close()` could close the connection or the file that another thread had just opened. This mostly concerns files on network filesystems such as NFS.
- **A long path segment can no longer crash or block the server through a route constraint**: `std::regex`, used for the groups, alternations and anchors, overflowed the stack (from about 300 characters with the 128 KiB stacks of musl), and several repetitions of the same characters (`[a-z]+[a-z0-9]*[a-z]+`) blocked an event loop for seconds. Constraints with back-references now only match values of at most 128 bytes with libstdc++. See [Path patterns](guides/routing.md#path-patterns).
- **Route constraints match the same values as `std::regex`**: lazy quantifiers (`\d+?`), escapes (`\t`, `\x41`, `\b`), and `\D`, `\W`, `\S` or `[:alpha:]` in a character class were taken for literal characters, `\s` missed `\f` and `\v`, and an invalid range (`[z-a]`) or quantifier (`a{3,2}`) was accepted instead of throwing `std::regex_error`. See [Path patterns](guides/routing.md#path-patterns).
- **`Router::allowedMethods()` returns no method for the trailing slash variant that the `Redirect` policy redirects** for a route with parameters too, as for the others: a `TRACE` request to it was answered with the methods of the other variant in its `Allow` header.
- **`DogStatsD` always throws `std::invalid_argument` for an unusable socket path** (a directory, a permission denied...): it was taken for a missing agent, and retried, when its error was the first message logged by the process.
- **A server that cannot bind its port always throws the error of `bind()`** (`Address already in use`...): it was replaced by an unrelated one (`Inappropriate ioctl for device`) when it was the first message logged by the process.
- **On Windows, the HTTP and WebSocket clients no longer take 2 s to connect to `localhost`** when the server only listens on IPv4, nor to fail when nothing listens on a loopback address (Windows 10 version 1709 or later).
- **`AERONET_BUILD_SHARED=ON` no longer breaks the build on Windows**, as the `debug` CMake preset and the default `x64-windows` triplet of vcpkg set it: aeronet exports no symbol from a DLL, so linking its libraries failed with `LNK1104`. They are now static there. See [Build products and developer tools](reference/configuration.md#build-products-and-developer-tools).

Found by the new fuzz tests, and by a review of their fixes.

- **Requests answered the same way whatever their reads**: a head over `maxHeaderBytes` is malformed (`400`) for a bare CR or LF in its first `maxHeaderBytes + 1` bytes, too large (`414`, `431`) otherwise, and the same holds for the trailers of a chunked body (with the same `400` message). Both depended on where the reads cut the request. See [Line endings](guides/requests.md#line-endings).
- **`maxHeaderBytes` counts the empty line ending the head**, as documented: heads 1 or 2 bytes over the limit were accepted.
- **A request line with a NUL byte after a method** (`GET\0 /`) is answered `400`: it was served as `GET`.
- **Empty query pairs are skipped** (`?&a=1&&b` gives `a=1` and `b=`), as by `URLSearchParams`: the key after an empty pair started with a NUL byte. See [Query parameters](guides/requests.md#query-parameters).
- **HTTP client: an invalid `Content-Type` in a response is ignored** (HTTP/1.1 and HTTP/2), the body being `application/octet-stream`: `std::invalid_argument` was thrown. See [Responses](modules/http-client.md#responses).
- **HTTP client: the same error whatever the reads**: over HTTP/1.1, a response with a bare CR beyond `maxResponseBytes`, or with a chunk-size or trailer line longer than `maxResponseBytes + 1` bytes, fails with `responseTooLarge`, as when received in several reads: received at once, it failed with `malformedResponse` or was accepted. See [Responses](modules/http-client.md#responses).
- **HTTP client: the framing of a chunked response is bounded**: received whole, its chunk-size lines (with their extensions) and trailers may take up to `maxResponseBytes` plus 5 bytes per byte of data, as on the server, then fail with `responseTooLarge`: endless trailer lines made the client buffer them without limit. See [Responses](modules/http-client.md#responses).
- **HTTP client: a corrupt body streamed to a sink always fails with `malformedResponse`**, like a buffered one: it failed with `responseTooLarge` when its decoded size was within `decoderChunkSize` of `maxDecompressedBytes`. See [Error model](modules/http-client.md#error-model).
- **HTTP client: a brotli body streamed to a sink is delivered as it arrives**: the end of a read decoding to more than the decoding buffer holds (32 KiB at first) waited for the next one, late when the server paused. See [Streaming response bodies](modules/http-client.md#streaming-response-bodies).
- **WebSocket: a compressed message of at most `maxMessageSize` is always accepted** (server and client): an incompressible one, larger once compressed, failed the connection with `1009`. See [Configuration](protocols/websocket.md#configuration).
- **`keepAliveTimeout` no longer counts the time spent by the handlers**: after a synchronous handler shorter than the timeout, the client only had the rest of it to send its next request, and a slow one pipelined behind an async handler closed the connection right after its response. See [Connections and keep-alive](guides/server-lifecycle.md#connections-and-keep-alive).
- **An exception at the end of a streamed response is handled like one of its handler** when the handler returned without calling `end()` (out of memory, for instance): over HTTP/1.1 it stopped the server, over HTTP/2 it closed the connection. Whoever calls `end()`, an exception while the head is written no longer makes a `500` follow a part of it, and one in the middle of an HTTP/2 frame closes the connection instead of sending corrupted frames. See [Errors](guides/streaming-responses.md#errors).
- **`stop()` no longer reads out of bounds when a connection arrives while a handler blocks the event loop** (Linux): the event of the listening socket, closed by `stop()`, was taken for the one of a connection, which could crash the server. See [Stopping](guides/server-lifecycle.md#stopping).
- **`MultipartFormData` can be copied and moved**: the parts of a moved form read their headers from the destroyed one, and a copy assignment did not compile. See [Forms and file uploads](guides/requests.md#forms-and-file-uploads).
- **`MultipartFormData`: the headers of a part end at its first empty line, before the next boundary**: the parser looked for it in the next parts, so a boundary holding `:` could make a part swallow the next one. An invalid form no longer keeps the parts parsed before its error. See [Forms and file uploads](guides/requests.md#forms-and-file-uploads).
- **JWT: a token has a single encoding**: `=` padding, or a last character of a segment with unused bits set, fails with `Malformed`, so that a signed token cannot be written in several ways. See [Security posture](modules/jwt.md#security-posture).
- **JWT: an EC key only verifies the algorithm of its curve** (`ES256` for P-256, `ES384` for P-384, `ES512` for P-521, RFC 7518 §3.4), and a key of another curve (`secp256k1`) is invalid: any `ES*` algorithm was accepted with any curve. See [Keys and algorithms](modules/jwt.md#keys-and-algorithms).
- **JWT: the header parameters that aeronet does not use (`x5t`, `cty`...) are ignored** (RFC 7515 §4): such a token failed with `Malformed`. See [Security posture](modules/jwt.md#security-posture).
- **JWT: a NumericDate beyond 64 bits (`1e300`) counts as ±2^53 seconds**: its conversion was undefined behavior, which could take a token valid forever for an expired one. See [Claim validation](modules/jwt.md#claim-validation).
- **HTTP client: a forward proxy may send interim `1xx` responses before the `2xx` opening a `CONNECT` tunnel** (RFC 9110 §15.2), which failed with `proxyError`. Its response heads are limited to 8 KiB whatever the reads. See [Forward proxy](modules/http-client.md#forward-proxy).
- **HTTP client: a URL whose brackets do not hold an IPv6 address (`http://[:]/`, `http://[1:::2]/`) is invalid**: it was requested with a `Host` that servers refuse with `400`. See [Requests](modules/http-client.md#requests).
- **HTTP client: an IPv6 URL through a cleartext forward proxy is sent as `http://[::1]:8080/path`**: the brackets were missing, and the request was refused. `originKey()` has them too. See [Forward proxy](modules/http-client.md#forward-proxy).
- **HTTP client: an `http` URL can no longer evict the `Secure` cookies of a domain by setting many cookies**: the non-secure cookies of a full domain are evicted first (RFC 6265bis §5.7). See [Cookies](modules/http-client.md#cookies).
- **HTTP client: the cookie jar follows RFC 6265bis**: a `SameSite=None` cookie without `Secure` is refused, an empty last `Domain` attribute makes the cookie host-only, and an expired cookie not removed yet no longer prevents an `http` URL or a script from setting one of its name. `CookieJar` throws `std::invalid_argument` for the URLs that `HttpClient` refuses. See [Cookies](modules/http-client.md#cookies).
- **HTTP client: a cookie whose replacement fails to allocate stays as it was** in the cookie jar, instead of being left corrupted.
- **A malformed duration string in a configuration file (`"5s` without its closing quote) reports the syntax error**, instead of an unrelated invalid duration, or of an assertion failure in Debug builds.
- **A duration too large for 64 bits of milliseconds in a configuration file (`"99999999999999999999s"`, `"300000000y"`) is an error**: it was silently read as `0` or another duration, or failed an assertion in Debug builds. See [Configuration files](modules/json-and-config-files.md).
- **A duration beyond 64 bits of milliseconds is dumped saturated in a configuration file**, instead of as another one (`-1s` for `std::chrono::seconds::max()`), and is an error as a JSON integer. See [Configuration files](modules/json-and-config-files.md).
- **OpenTelemetry: the name of a gauge, a timing or a histogram can be a temporary string**: `TelemetryContext` kept a view of it, so that later values could be recorded for another metric. See [Metric labels](operations/observability.md#metric-labels).
- **Security: a compressed response of an async handler no longer receives the body of another one**: when a handler called `body()` on a response of `makeResponse()` then suspended (`co_await`), the responses built meanwhile on the same event loop used the same encoder: a client could receive the response of another one, or an empty body. Upgrade if you use async handlers with a codec compiled in. See [Direct compression](guides/compression.md#direct-compression).
- **HTTP client: requests built at the same time with `requestCompression` keep their own body**: the body of the second one could be sent for the first, or the request throw `std::runtime_error`, as did a kept request whose body compressed more than 1000 times. See [Direct compression](guides/compression.md#direct-compression).
- **HTTP client: a request following a TLS setup failure through a proxy** (a host too long for the SNI) no longer times out.
- **Removing one of several `Content-Encoding` lines keeps the automatic compression disabled**: the body, already encoded, was compressed again under a second `Content-Encoding`. Removing the body now removes all these lines, instead of the last one only. See [Send your own encoding](guides/compression.md#send-your-own-encoding).
- **HTTP client: a response whose `Content-Encoding` is kept (decompression disabled)**, returned by a handler, is no longer compressed again by the server.
- **macOS: timeouts shorter than `pollInterval` (500 ms by default) are enforced on time**, as on Linux: `keepAliveTimeout`, `headerReadTimeout`, `bodyReadTimeout` and the TLS `handshakeTimeout` were only checked when a poll timed out, or every `pollInterval` under load. See [Settings](operations/performance.md#settings).
- **HTTP client: a `ResponseBodySink` writing to a closed pipe or socket no longer raises `SIGPIPE`** on Linux, which terminates the process by default: its write fails with `EPIPE`, and it can stop the transfer. This was the case over `https` only, and not for a response without body. See [Streaming response bodies](modules/http-client.md#streaming-response-bodies).
- **HTTP client: writing on the connection of an `upgrade()` closed by the server, over TLS or with `Transport::sendFile()`, no longer raises `SIGPIPE`** on Linux: the write fails. See [Protocol upgrades](modules/http-client.md#protocol-upgrades).
- **Web pages: a host with a percent-encoded letter is in lower case**, as in browsers: `https://%45xample.com/` had another origin than `https://example.com/`.

### Performance

- **Idle connections take 60 to 65% less memory**: about 0.8 KB instead of 2.1 over HTTP/1.1, 3.5 instead of 10.2 over HTTP/2 and 1.2 instead of 3.0 for a WebSocket (cleartext, kernel memory excluded). The request objects are now shared by the connections of an event loop: `Http2Config::maxRecycledRequests` (now 64 by default) is a number per event loop, no longer per connection. See [How a request is served](operations/performance.md#how-a-request-is-served).
- **HTTP/2 connections waiting for their client cost less CPU**: a single one made each maintenance of the server (every `pollInterval`, 500 ms by default) scan all the connections, HTTP/1.1 ones included. They are now checked when one of their timers elapses: 3.7 to 5.5 times less time per maintenance with 100 to 10,000 of them. See [Connection lifetime](protocols/http2.md#connection-lifetime).
- **On Windows, idle connections no longer slow down the event loop**: it scanned all its sockets at each poll (`WSAPoll()`), and now waits for the ready ones on an I/O completion port. With 100 active connections among 1000 idle ones, 70% more requests per second; with 8 among 5000, 66,000 instead of 820. Up to 10% fewer with 8 to 32 connections and no idle one. See [Many idle connections on Windows](operations/performance.md#many-idle-connections-on-windows).
- **Files that are not in the page cache are loaded by background threads** (Linux and Windows, `HttpServerConfig::maxFileLoadThreads`, 4 per event loop by default), those of the static file handler included, whatever their size, and list its directories (on every system): the other connections no longer wait for the disk. See [Files read from the disk](operations/performance.md#files-read-from-the-disk).
- **Static file handler**: fewer system calls and a single allocation per response: 8 to 11% more requests per second on one core for files of 1 KiB. The handler takes less than half the time for a file that is not in its header cache, and a fifth of it for a `304`, answered without opening the file. See [Caching and conditional requests](guides/static-files.md#caching-and-conditional-requests).
- **Connections closed after a single request take about 7% less server CPU** (cleartext, loopback) when the request comes with the connection: they are not registered in the event loop. See [How a request is served](operations/performance.md#how-a-request-is-served).
- **HTTP/1.x file responses take 2 to 5% less CPU over plaintext connections** on Linux: two system calls fewer per response with `TCP_NODELAY`. `HttpServerConfig::inlineFileThresholdBytes` defaults to 16 KiB (was 64 KiB, still the case over TLS without kTLS), 16% less CPU for files of 64 KiB. See [Settings](operations/performance.md#settings).
- **An idle HTTPS connection releases the buffer of the last file sent without kTLS**, up to 128 KiB, with those of OpenSSL. See [Memory of idle connections](protocols/tls.md#memory-of-idle-connections).
- **`deferWork()` runs on a thread pool** instead of starting a thread per call: about 2 µs of event loop time per call instead of 10 to 15, and no allocation. 2.3 to 3.9 times more requests per second on a trivial deferred handler, 1.9 to 2.3 times with 1 ms of blocking on one core. Threads start on demand, are reused (`thread_local` values persist) and stop after `threadPool.idleThreadTimeout` (10 s) without work. Past `threadPool.maxQueuedTasks` waiting functions (no limit by default), `co_await` throws `std::system_error` (`std::errc::resource_unavailable_try_again`), to answer `503`. See [Performance](guides/async-handlers.md#performance).
- **HTTP/2 responses of async handlers whose `deferWork()` completes together are written together**, instead of one system call each: about twice as many requests per second for small responses with 100 streams per connection (h2c, loopback), no change with a single one. See [What the numbers mean](guides/async-handlers.md#what-the-numbers-mean).
- **Hash maps of amc 2.9.0** instead of the vendored `bytell_hash_map`: about 5% less server CPU per HTTP/2 request and 11 to 14% per HTTP/1.1 request of 50 headers.
- **HTTP/1.1 responses stored in a single buffer are encrypted in place** over user-space TLS, instead of being copied into a record first: about 7% less time to encrypt and write a response of 16 KB, no measurable change up to 4 KB. See [TLS record I/O](protocols/tls.md#tls-record-io).
- **HTTP/2 requests take less server CPU**: about 23% less to serve a small `GET` with one header, 19% with 12 headers and 13% with 24 (measured without the socket nor TLS). The streams are found without hashing, a request answered at once is no longer registered with the ones that wait, and the HPACK dynamic tables no longer allocate memory for each field. See [Protocol support](protocols/http2.md#protocol-support).
- **HTTP/2 response bodies larger than the flow-control window are sent without copy**, and request bodies received in a single DATA frame are read without copy: 60 to 85% less CPU to queue responses of 100 to 400 KB on a few streams, 27 to 47% less for request bodies of up to 16 KB. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **Many HTTP/2 responses downloaded at once over a connection take less server CPU**: about 60% less to queue 32 bodies of 400 KB, 80% less for 100 (measured without the socket nor TLS), as the server no longer visits all of them each time it gets credit. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **HTTP/2 downloads of large files reuse their read buffers**: about 70% less CPU to read and queue cached files of 1 MiB or more. Each event loop keeps up to 2 MiB of them while files are sent. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **HTTP/2 files are sent with `sendfile()` to the clients accepting large DATA frames** (from 128 KiB; Go clients and proxies accept 1 MiB), over cleartext and kTLS connections on Linux: about 20% less server CPU for files of 1 MiB, 35% for 16 MiB (cleartext, loopback). See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **Large HTTP/2 responses are sent with `MSG_ZEROCOPY`** over cleartext connections to another host on Linux, like the HTTP/1.1 ones (`zerocopyMode`, from `zerocopyMinBytes`): 5 to 15% less server CPU for bodies of 128 KiB, 31% for 1 MiB with the default frame size (simulated link of 25 Gb/s). `maxZerocopyPendingBytes` is now 8 MiB by default instead of 4 MiB, for the clients downloading several bodies at once. See [HTTP/2 bodies](operations/performance.md#http2-bodies).
- **`MSG_ZEROCOPY` works with the usual locked memory limit of 8 MiB** (`RLIMIT_MEMLOCK`, the default of systemd services) for HTTP/1.1 responses of several MiB: each send counted the whole rest of the response against it, so that they were copied. About 50% less server CPU for responses of 4 and 16 MiB with this limit (simulated link of 25 Gb/s). Once it is exhausted, the server copies until a send completes, for one second at most, instead of always one second. See [Locked memory](operations/performance.md#locked-memory).
- **Query strings are decoded in linear time**: many percent-encoded parameters took quadratic time. 1.3 to 1.5 times faster for a few escaped parameters, 5 to 6 times for 256. See [Query parameters](guides/requests.md#query-parameters).
- **HTTP/1.1 request heads take about 30% less CPU time to parse** with the headers of a browser or an API client, 37% with a long target.
- **`makeResponse()` reuses the buffer of a sent HTTP/1.1 response** instead of allocating: about 10% less CPU time in user space for a response built header by header, no measurable change for a tiny one.
- **`makeResponse()` reserves the room of the `Connection` header** of the HTTP/1.x responses that need one (`Connection: close`, HTTP/1.0): their body is no longer moved when they are finalized. About 20% less time to make and finalize a response of 4 KiB, 35% for 64 KiB.
- **Route constraints made of characters and classes (`[0-9]+`, `[a-z0-9-]{3,32}`) match about twice as fast**, and 20 times with `^` and `$` around them, no longer matched by `std::regex`. Those with groups or alternations take about 0.2 µs more, the price of a bounded time and stack.
- **HTTP/1.1 streamed responses are written from the data of the handler**, without copying it first: 17% more requests per second (loopback) with writes of 256 KiB, up to 4% with smaller ones. See [How it works](guides/streaming-responses.md#how-it-works).
- **HTTP client: HTTP/2 requests with a body take less CPU**: about 25% less for bodies of 100 B to 4 KB, and for 1 MiB more than 40% less in cleartext and 20% over TLS (loopback). The headers, body and trailers are written together, and a body in memory is sent without copy. The responses are received with fewer copies and allocations: a single one for a small response. See [HTTP/2](modules/http-client.md#http2).
- **HTTP client: a request given by const reference is sent without copy**, over HTTP/1.1 and HTTP/2: it was copied with its body at each call. 24% less client CPU to send a body of 1 MiB again (loopback), about 12% for 64 KiB, no measurable change up to 1 KiB. A body compressed by `body()` is no longer decoded and compressed again at each call. See [Sending a request several times](modules/http-client.md#sending-a-request-several-times).
- **HTTP client: `post()` and `put()` send a body above 16 KiB without copying it**, nor allocating its size, and neither do the HTTP/1.1 requests with cookies of the jar or without keep-alive, whose body was copied to a buffer that the client kept. About 20% less client CPU for a body of 1 MiB, 5% for 64 KiB (loopback). See [Sending a request several times](modules/http-client.md#sending-a-request-several-times).
- **HTTP client: HTTP/1.1 responses take 10 to 17% less CPU to parse** when their body is small: their status line and headers are stored in a single allocation, instead of a buffer that grew as headers were added.
- **HTTP client: large HTTP/1.1 responses take less CPU**: about 15% less for a body of 32 KiB, 20% for 128 KiB and 25 to 45% for 1 MiB, chunked, streamed to a sink or not (loopback), with fewer reads and no regrowth of the buffer. A buffered chunked body no longer takes twice its size in memory, and a `Content-Length` above `maxResponseBytes` fails at once. See [Responses](modules/http-client.md#responses).
- **HTTP client: large compressed HTTP/1.1 responses are returned earlier**, decoded while they are received on fast networks: 11 to 33% less time for a decoded body of 1 to 8 MiB at 1 Gb/s, 16 to 45% at 2.5 Gb/s (simulated links), for up to 0.7 ms more CPU. See [Compression](modules/http-client.md#compression).
- **Decompression takes half the memory**: the decoded bodies of the HTTP client, and those of the requests of a server, kept a second buffer of the same size, only needed by stacked codings. About 12% less CPU to decode a gzip body of 8 MiB.
- **HTTP client: waits without an event loop**: a client no longer opens an epoll or kqueue descriptor, nor wakes up every 25 ms while it waits for a response, and the first request of a client takes about 6% less CPU (loopback).
- **HTTP and WebSocket clients: TLS connections read ahead**, as the server ones do: the header and the body of a TLS record are read by one system call instead of two. 4 to 8% less client CPU for responses of 1 KiB to 1 MiB over HTTP/1.1 and HTTP/2 (loopback). A TLS 1.3 session ticket received right behind a response no longer prevents the reuse of its HTTP/1.1 connection. See [Connections](modules/http-client.md#connections).
- **HTTP and WebSocket clients: 3 fewer system calls per TLS exchange on Linux**, 4 instead of 7 for a small request on a kept connection, and one fewer per connection: `SIGPIPE` is no longer blocked around the writes, sent with `MSG_NOSIGNAL`. 14% less client CPU for a small `GET`, 8% for a body of 64 KiB (loopback).
- **HTTP client: an HTTP/2 request without keep-alive takes a system call less** when the `SETTINGS` of the server come with its response, as with aeronet: about 11% less client CPU for a small `GET` in cleartext (loopback), no measurable change over TLS. See [Connections](modules/http-client.md#connections).
- **HTTP client: idempotent HTTP/2 requests without body sent back to back take a system call less**: about 8% less client CPU for a small `GET` in cleartext, 7% over TLS (loopback). See [HTTP/2](modules/http-client.md#http2).
- **HTTPS server: 6 to 7% less CPU** on Linux without kTLS (small responses and files of 1 MiB, loopback): the TLS records are written by `send()` instead of `write()`, and accepting a connection takes one system call less.
- **Closing a connection takes one system call less** on Linux and macOS: about 2% more connections per second with `Connection: close` (Linux, loopback).

### Others

- **Dependencies**: amc 2.8.1 to 2.9.0, whose hash maps replace the vendored `flat_hash_map` (no license).
- **Fuzz tests** with [FuzzTest](https://github.com/google/fuzztest): new `AERONET_BUILD_FUZZ_TESTS` option (Clang on Linux), run briefly by CI and for longer every night: HTTP/2 frame header, HTTP/1.1 request heads, the whole HTTP/1.1 pipeline served in memory, the client response parser, WebSocket frames, connections, compression and handshakes, multipart forms, static file ranges and preconditions, JWT, the client URLs, proxy tunnels and cookie jar. See [Fuzzing](development/testing.md#fuzzing).
- **LAN tests**: new `AERONET_BUILD_LAN_TESTS` option (Linux) building `aeronet-lan-server`, run on another host of the network than its client `lan_test`, and `scripts/lan-tests.sh` running both over ssh: `MSG_ZEROCOPY` sends that the kernel does not copy, the bytes of pipelined zerocopy responses, Nagle's algorithm with real TCP segments, kTLS, HTTP/2 and WebSocket over a real network. See [LAN tests](development/testing.md#lan-tests).

## [1.8.0] - 2026-12-04

### 1.8.0 Highlights

The most important changes. Upgrade especially if one of these applies to you:

- **New client modules**: WebSocket client, cookies in `HttpClient`, HTML parsing with CSS selectors, JavaScript pages (experimental) and Protocol Buffers bodies.
- **Security**: open redirect through `//` paths, HTTP/2 request smuggling and floods (Rapid Reset, MadeYouReset, empty frames), credentialed CORS for the `null` origin, compression bombs, memory exhaustion through chunk extensions, a crash on a crafted HPACK string length and an out-of-bounds read on `Sec-WebSocket-Key`.
- **Crashes and freezes**: route timeouts during deferred work or on a stalled HTTP/2 connection, invalid `Origin`, files shrinking while sent, failing `epoll_wait()`, large chunked uploads, `CONNECT` to a refusing host.
- **Broken connections**: wrong response framing (streamed bodies not matching `contentLength()`, bodies on `204`, `304` or `HEAD` errors, truncated br and zstd bodies), ignored `Http2Config` settings and HPACK desynchronizations.
- **Performance and memory**: no more 40 ms delayed acknowledgments over TLS, a third of the memory for idle TLS connections, a faster and bounded br encoder (default quality 4), HTTP/2 requests 8 to 23% cheaper, OpenTelemetry spans 18 times cheaper, much faster compilation.
- **Packaging**: installed packages (CMake install, vcpkg, Conan) now work for their consumers.

### 1.8.0 Breaking changes

#### Behavior

- **kTLS is off by default** (`TLSConfig::ktlsMode`, was `Opportunistic`): it served in-memory bodies of 64 KiB to 1 MiB 18 to 54% slower than user-space TLS, only files sent with `sendfile()` gained. For large files, use `withTlsKtlsMode(TLSConfig::KtlsMode::Opportunistic)`. See [Kernel TLS](protocols/tls.md#kernel-tls-ktls).
- **br compresses at quality 4 by default** (was 11), for responses and `HttpClient` request bodies: 100 to 400 times faster, 10 to 20% larger (still at least as small as default gzip on JSON, HTML and JavaScript), and 15 MiB of encoder memory after a 1 MiB body instead of 60. `brotli.quality = 11` restores the previous output. See [Response compression](guides/compression.md#response-compression).
- **New HTTP/2 limits, on by default**: `pingInterval` 30 s (was off), `streamIdleTimeout` (new, 60 s), `maxResetStreams` (new, 1000), `settingsTimeout` and `maxStreamsPerConnection` (were ignored). See [Connection lifetime](protocols/http2.md#connection-lifetime).
- **Stricter requests**: `400` for `%2F` in the path, a repeated singleton field such as `Authorization` or `Content-Type` (`PROTOCOL_ERROR` reset over HTTP/2), a fragment in the target, an invalid `Host`, `:authority`, `CONNECT` host or HTTP version, `TRACE` with content and more forbidden request trailers. `415` beyond 5 stacked content codings (also for `HttpClient` responses). See [Requests](guides/requests.md#query-parameters), [Header names](guides/requests.md#header-names), [Host header field](guides/requests.md#host-header-field) and [Request body decompression](guides/compression.md#request-body-decompression).
- **Responses**: HTTP/1.0 requests get an `HTTP/1.1` status line and an explicit `Connection` header, a directory with an index file is redirected to its URL with a slash (`301`), compressed responses carry a weak `ETag` (still matched by `If-None-Match`), and `206` responses are never compressed (`status(206)` on a directly compressed body throws `std::logic_error`). See [Connections](reference/http-conformance.md#connections), [Mapping paths to files](guides/static-files.md#mapping-paths-to-files) and [Entity tags](guides/compression.md#entity-tags).
- **`StaticFileConfig::maxMultipartBodySize` defaults to 1 MiB** (was 32 MiB), and it and `inlineFileThresholdBytes` cannot exceed `kMaxInMemoryBodyBytes` (2 MiB). See [Ranges](guides/static-files.md#ranges).
- **WebSocket `onClose` also reports closes without closing handshake** (1006): each connection ends with exactly one `onClose` or `onError`, so callback state must outlive the connections. See [Callbacks](protocols/websocket.md#callbacks).
- **Spans are recorded and exported by aeronet**, which no longer links the trace SDK and span exporters of opentelemetry-cpp. Its resource, OTLP HTTP client and `OTEL_EXPORTER_OTLP_TRACES_*` variables still apply, but not the `OTEL_BSP_*` variables (batches of 512 spans, at most 2048 waiting, one warning per batch for dropped spans), `OTEL_SPAN_*` limits or the `http/json` protocol (always protobuf). Invalid UTF-8 attributes are sent as bytes, server destruction exports the spans still in progress, and `http.request` no longer has `http.duration_us` (use the span duration). A custom `Span` implements `recycle()` (as `delete this`), called by the new `SpanPtr` deleter, and spans must be released before their `TelemetryContext` is destroyed or assigned. See [Spans](operations/observability.md#spans) and [Built-in instrumentation](operations/observability.md#built-in-instrumentation).

#### API

- **Headers include less**: the umbrella headers no longer include Glaze, so include `aeronet/http-json.hpp` for `bodyJson()`, `bodyYaml()`, `bodyAs<T>()` and `bodyAsYaml<T>()` (compile error otherwise), `aeronet/json-serializer.hpp` for `SerializeToJson()`, and `aeronet/aeronet-config.hpp` or `aeronet/http-client-config-glaze.hpp` to serialize configurations. aeronet headers no longer include `<glaze/glaze.hpp>`, the calendar and formatting parts of `<chrono>`, nor `<format>` from `aeronet/log.hpp`: include what you use. See [JSON and YAML bodies](modules/json-and-config-files.md#json-and-yaml-bodies).
- **`aeronet::log` is no longer the spdlog namespace**: it keeps `trace()` to `critical()`, `set_level()`, `get_level()` and `level::`, writing through the default spdlog logger without throwing (`aeronet/log-noexcept.hpp` is removed). Call `spdlog::` for the rest, and set the level with `log::set_level()`. Formatting supports `bool`, `char`, integers, `float`, `double`, strings and `void*` only (format other types into a string first), one replacement field per argument, without `L`, `?`, dynamic width or precision and argument indexes. See [Logging](operations/observability.md#logging).
- **Reserved and invalid headers throw `std::invalid_argument` in every build**: `transfer-encoding`, `connection`, `date`, `trailer`, `te` or `upgrade` set by a handler, an upper-case runtime `LowerAsciiKey` and forbidden trailers. See [Reserved headers](guides/responses.md#reserved-headers) and [Trailers](guides/responses.md#trailers).
- **A streamed body must match its `contentLength()`**: writing beyond it returns `false`, `end()` before it fails the writer, and `contentLength(0)` declares an empty body (it meant no length). See [Streaming responses](guides/streaming-responses.md#how-it-works).
- **`0` no longer means disabled or unlimited, `max()` does**. `validate()` rejects 0 for the server `keepAliveTimeout`, `headerReadTimeout` and `bodyReadTimeout` (`max()` by default), `TLSConfig::handshakeTimeout` and `maxConcurrentHandshakes`, `WebSocketConfig::idleTimeout`, `maxMessageSize` and `maxFrameSize`, `Http2Config::settingsTimeout`, `pingInterval`, `pingTimeout` and `maxStreamsPerConnection`, and the client `keepAliveTimeout`. The `HttpClient` cache is enabled by `cache.maxEntries` instead of `refreshPeriod`: `withCache()` sets both, configuration files must set `maxEntries`. Long timeouts are accepted (a per-route `timeout()` is capped instead of throwing). See [Server configuration](reference/server-configuration.md) and [Client configuration](reference/client-configuration.md).
- **Other validation**: no `location` or `content-encoding` in `globalHeaders`, no `"h2c"` in ALPN (list `"h2"`), no negative `WebSocketConfig::closeTimeout`, no NaN `TelemetryConfig::sampleRate`. See [Configuration](protocols/websocket.md#configuration).
- **Feature-dependent API**: server TLS configuration only exists with `AERONET_ENABLE_OPENSSL` (builds without it served TLS listeners in clear text), and WebSocket compression with `AERONET_ENABLE_ZLIB`. `TLSConfig` and `TLSInfo` moved to `aeronet_tls`, include paths unchanged. See [TLS](protocols/tls.md).
- `WebSocketConfig` moved to `aeronet/websocket-config.hpp` (still included by `websocket-handler.hpp`), and `upgrade::IsSameOriginRequest()` takes whether the connection uses TLS.
- **`B64EncodedSha1` is no longer a `std::array<char, 28>`** (returned by `ComputeWebSocketAccept()`, and the type of `UpgradeValidationResult::secWebSocketAccept`): read its characters with `sv()`.
- **32-bit targets are rejected** (they never worked). See [64-bit targets only](getting-started/install.md#64-bit-targets-only).

### 1.8.0 New features

- **WebSocket client** (`WebSocketClient`): many `ws://` and `wss://` connections polled from one thread, with `permessage-deflate`, pings and timeouts, automatic reconnection, `receive()`, thread-safe posting and outer event loop integration. New `HttpClient::upgrade()` for any `101` protocol. `AERONET_ENABLE_WEBSOCKET` now defaults to `ON` without the server too. See [WebSocket client](protocols/websocket-client.md).
- **Cookies in `HttpClient`** (`withCookies()`, off by default), following RFC 6265bis, managed through `cookieJar()`. See [Cookies](modules/http-client.md#cookies).
- **HTML parsing and CSS selectors** (`AERONET_ENABLE_HTML`, lexbor; vcpkg `html`, Conan `with_html`): `HtmlDocument` parses as browsers do, queries, reads and modifies the tree. See [HTML parsing](modules/html.md).
- **JavaScript pages**, experimental (`AERONET_ENABLE_JS`, QuickJS-ng; vcpkg `js`, not in Conan): `WebClient::navigate()` loads a page and runs its scripts over browser-like DOM bindings, enough for a React production build to render, with bounded resources and Local Network Access protection. New `HttpClient::requestUpdating()` and `CookieJar::setDocumentCookie()`. See [JavaScript pages](modules/web.md).
- **Protocol Buffers bodies** (`AERONET_ENABLE_PROTOBUF`, header-only; vcpkg `protobuf`, Conan `with_protobuf`): `bodyProto()`, `bodyAsProto<T>()` (binary or ProtoJSON) and `makeProtoResponse()` negotiating with `Accept`. See [Protocol Buffers](modules/protobuf.md).
- **Strict SNI** (`TLSConfig::sniMustMatch`, off by default): the handshake fails for an unknown or missing server name. See [Strict SNI](protocols/tls.md#strict-sni).
- **Other additions**: `HttpServerConfig::socketSendBufferBytes`, `CompressionConfig::addVaryAcceptEncodingToUncompressed`, `headerAppendValueIfAbsent()`, `headerInlineAddLine()` (a header value written in place), `Router::supportedMethods()`, `HttpRequest::IsValidUrl()`, `HttpRequestView::bodyCompressionOutlook()`, `File::isRegularFile()`, `ServerStats::tlsIdleBufferReleases` and new `aeronet.connections.*` and `aeronet.http2.streams.*` counters. See [Server configuration](reference/server-configuration.md#event-loop-buffering-and-performance-controls) and [Status and headers](guides/responses.md#status-and-headers).

### 1.8.0 Bug fixes

#### HTTP/1.1

- **Parsing**: malformed input is answered `400` at once instead of timing out, empty lines before a request line are ignored, a too long target is `414` (was `431`), a `Transfer-Encoding` not ending with `chunked` is `400` (was `501`), absolute-form targets are routed by their path (their authority replaces `Host`), `obs-text` is accepted, an invalid `Content-Length` is rejected before any response, merging a repeated field no longer corrupts another one and repeated `Cookie` lines are joined with `; `. See [Message parsing](reference/http-conformance.md#message-parsing), [Request target forms](guides/requests.md#request-target-forms) and [Header values](guides/requests.md#header-values).
- **Chunked bodies**: decoding is linear (128 MiB took 15.7 s), chunk-size and trailer lines are bounded by `maxHeaderBytes`, oversized chunks are refused when announced, the framing is bounded (`413`: chunk extensions made the server buffer 62 MB for a body limited to 10,000 bytes), and repeated trailers no longer produce made-up ones. See [Chunked bodies and trailers](guides/requests.md#chunked-bodies-and-trailers).
- **`Expect` and `TRACE`**: no `100 Continue` when the final status is already known, no `1xx` to HTTP/1.0 clients, and `TRACE` echoes the request as received, without credentials. See [Expectations](guides/requests.md#expectations).
- **Slow, half-closed and closed clients**: pipelined requests behind a slow reader are no longer answered `414` or `408`, a buffered response above `maxOutboundBufferBytes` no longer closes its connection (it did behind pipelined responses, or when the socket did not take it at once, as with the small send buffers of macOS, the client reusing the connection meanwhile and its next request getting no response), half-closing clients receive the whole response, stalled readers are closed after `keepAliveTimeout`, connections closed during a file response release the file and TLS session, and idle buffers above 64 KiB shrink. See [Connections and keep-alive](guides/server-lifecycle.md#connections-and-keep-alive).
- **CONNECT**: the `200` waits for the connection to the target (a refusing target got a `200`, then the `502` as tunnel bytes), the first bytes of the target no longer land inside the responses to the requests pipelined before the `CONNECT`, tunnels no longer keep the event loop busy on Windows, a write to a target that closed its connection no longer raises `SIGPIPE` on macOS, a client half-closing while its target was resolved, the target refusing, no longer crashes the server, and a burst of tunnel bytes above a `maxOutboundBufferBytes` set below `maxPerEventReadBytes` (128 KiB) is relayed whole (its end waited for more bytes from the same side). See [HTTP/1.1 tunnels](protocols/connect.md#http11-tunnels).
- **Timeouts**: pipelined requests count them from their own start (wrong after 49.7 days of uptime), and per-route timeouts count from the head, end with a streamed response and no longer expire at once near their maximum. See [Limits and timeouts](guides/requests.md#limits-and-timeouts).
- **Streamed responses**: input following the request (a pipelined request, or the empty line some clients send after a `POST` body) no longer holds back the streamed response, head included, until the handler returns or 64 KiB are written. See [Streaming responses](guides/streaming-responses.md#how-it-works).

#### Responses, compression, static files and CORS

- **Statuses without content and `HEAD`**: no body or chunked framing on `204`, `205` and `304` (read as the next response), also when the response middleware sets them on a streamed response (a streamed `204` it turns into a `200` now sends its body instead of leaving the client waiting), nor on errors to `HEAD`, which now has the headers of `GET`, and `bodyAppend()` on a `HEAD` response no longer corrupts memory. See [Statuses without content](guides/responses.md#statuses-without-content).
- **Responses**: `405` has `Allow`, `OPTIONS *` lists the server methods, `Date` is the generation time and streaming routes serve HTTP/1.0 clients.
- **Redirects stay on the site**: no more `Location: //evil.example`, nor header injection through directory names. See [Trailing slashes](guides/routing.md#trailing-slashes).
- **Compression**: decompression bounds are enforced while decoding (server and `HttpClient`), on-the-fly compression no longer keeps a wrong `Content-Length`, br and zstd no longer truncate large incompressible bodies, the br encoder no longer hoards memory (1 GiB after an 8 MiB response at quality 11), negotiation follows RFC 9110, `contentTypeAllowList` ignores media type parameters and covers streamed responses, and a quoted `;` no longer splits a parameter. See [Request body decompression](guides/compression.md#request-body-decompression), [Streaming responses](guides/compression.md#streaming-responses), [Encoder memory](guides/compression.md#encoder-memory) and [Negotiation](guides/compression.md#negotiation).
- **Static files**: a shrinking file no longer freezes the server, a FIFO cannot block the event loop, conditional requests and ranges follow RFC 9110, dates before 1970 are rounded correctly, and large directory listings are much faster. See [Transfers](guides/static-files.md#transfers) and [Caching and conditional requests](guides/static-files.md#caching-and-conditional-requests).
- **CORS**: `allowAnyOrigin()` with credentials no longer grants the `null` origin nor stops the server on a non-ASCII `Origin` over HTTP/2, responses without `Origin` vary on it, and `allowAnyRequestHeaders()` covers `authorization`. See [CORS](guides/cors.md#behavior).

#### Async handlers

- **Crashes**: route timeouts during deferred work no longer corrupt memory or dereference a null pointer, and an early `readBody()` throws `std::logic_error`. See [Time out slow requests](guides/async-handlers.md#time-out-slow-requests).
- **Request data and bodies**: requests no longer change under deferred work, a suspended handler no longer reads the upload of another client, work captures are destroyed before the handler resumes, compressed bodies can be read in chunks, early `body()` no longer loses the body, `keepAliveTimeout` closes stalled uploads, `bodyReadTimeout` no longer interrupts deferred work, and `maxConcurrentStreams` bounds the deferred work of reset HTTP/2 streams. See [What a work function may do](guides/async-handlers.md#what-a-work-function-may-do) and [Reading the request body](guides/async-handlers.md#reading-the-request-body).

#### HTTP/2 and HPACK

- **Connection lifetime**: `settingsTimeout`, `pingInterval`, `pingTimeout`, `maxStreamsPerConnection` and `enablePriority` are no longer ignored, dead connections with open streams are closed, a graceful `GOAWAY` (either side) serves the open streams, an idle connection closes with a graceful `GOAWAY` (its client knows that a request crossing the close was not processed), also with `enableKeepAlive` set to `false` (HTTP/1.1 only: an idle HTTP/2 connection was then never closed), and a connection closed by the server lingers (`lingeringCloseTimeout`), so that its client reading the end of a response does not reset it and lose that end. The `GOAWAY` of a connection error is its last frame: the responses waiting for credit or for the output, the bytes of its tunnels and the responses of async handlers completing later were sent behind it (a whole file, for a client granting credit along with its frame in error). See [Connection lifetime](protocols/http2.md#connection-lifetime).
- **HPACK**: no more table desynchronization (`COMPRESSION_ERROR` on every later request, server and client), out-of-bounds read on a crafted string length (crash) or 4 GiB decoder table. See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **Abuse bounds**: Rapid Reset (CVE-2023-44487), MadeYouReset (CVE-2025-8671) and empty frames floods (CVE-2019-9518) close the connection, idle streams are closed, a header block whose `CONTINUATION` frames never end closes the connection after `streamIdleTimeout` (it was kept forever) and priority cycles are impossible.
- **Slow readers**: the frames of a client are read while the output of its connection waits for the socket, up to `maxOutboundBufferBytes`. Its uploads, new requests, `WINDOW_UPDATE` and `RST_STREAM` frames waited for the end of a download that it read slowly, and a cancelled download was sent whole. The credit of an upload (`WINDOW_UPDATE`) and the acknowledgement of a `PING` are sent ahead of the output already queued instead of behind it. Downloads limited by the credit of the connection take turns: one of them got it all until its end, the others nothing. See [Flow control and memory](protocols/http2.md#flow-control-and-memory). The end of a buffered response that its client reads slowly, without sending anything, is no longer cut at `keepAliveTimeout`, and a client that stops reading it is closed with `enableKeepAlive` set to `false` too. See [Connection lifetime](protocols/http2.md#connection-lifetime).
- **Streamed files**: a `writer.file()` without bytes to send (`HEAD` request, empty file or slice) ends its stream: it stayed open, so the client waited for the end of the response and the connection refused new streams once 100 of them were left open. See [Files](guides/streaming-responses.md#files).
- **Conformance**: connection-specific fields make requests malformed (smuggling through `transfer-encoding`) and are dropped from responses, stream errors no longer fail the connection, a file failing at the start of a response resets its stream, the `503` for excess pending output keeps CORS headers, the `200` of a `CONNECT` waits for the connection to the target (a refusing target is `502`, not a `200` then a `CONNECT_ERROR` reset), a `CONNECT` whose `HEADERS` end the stream half-closes the connection to the target (which waited for bytes that never came), a client raising `SETTINGS_INITIAL_WINDOW_SIZE` resumes the tunnels waiting for credit (only a `WINDOW_UPDATE` did: the bytes of their target stayed in the server), a failure of the target of a tunnel resets its stream with `CONNECT_ERROR` and a reset stream resets the connection to its target (both were ended as if closed, hiding the loss of the bytes in flight), and the end of a target ends its stream without closing the connection to it, the bytes the client still sends being delivered (they were dropped, and the stream could stay open without credit), as when the end arrives with its last bytes (it could stay unread), and a tunnel relaying its target while a response of another stream completes no longer fails with `CONNECT_ERROR`, losing bytes (with `maxOutboundBufferBytes` below `maxPerEventReadBytes`, it could send beyond the credit of its stream). See [Request validation](protocols/http2.md#request-validation) and [CONNECT over HTTP/2](protocols/connect.md#connect-over-http2).

#### WebSocket

- **permessage-deflate** with context takeover (the default) no longer corrupts the messages following an incompressible one, and follows RFC 7692. Large message buffers are freed after delivery. See [Compression](protocols/websocket.md#compression-permessage-deflate) and [Configuration](protocols/websocket.md#configuration).
- **Endpoints and callbacks**: the `With*Callbacks()` and `WithFullConfig()` factories of `WebSocketEndpoint` apply to all connections (not only the first), and a throwing callback fails its connection (1011) instead of stopping the event loop. See [Defining endpoints](protocols/websocket.md#defining-endpoints) and [Callbacks](protocols/websocket.md#callbacks).
- **Handshake and close** follow RFC 6455 (scheme in the same-origin check, versions, close codes and reasons, `1001` on drain, unpredictable masking keys), and a non-ASCII `Sec-WebSocket-Key` is `400` instead of read out of bounds. See [Closing connections](protocols/websocket.md#closing-connections).

#### HTTP client

- **Responses**: malformed HTTP/1.1 and HTTP/2 responses are rejected, every `Content-Encoding` line is decoded, extra bytes close the connection, `Set-Cookie` fields stay separate, interim `1xx` headers are not merged into the final response, and connection-specific headers are not sent over HTTP/2. See [Responses](modules/http-client.md#responses) and [HTTP/2](modules/http-client.md#http2).
- **Early responses** stop the upload, and `Expect: 100-continue` is supported (`expectContinueTimeout`). See [Early responses and `Expect: 100-continue`](modules/http-client.md#early-responses-and-expect-100-continue).
- **URLs and redirects**: hosts are checked (CR LF injected headers; now invalid URLs), query-only and `?q=1` URLs are resolved correctly, redirects through a cleartext proxy no longer corrupt the request head, and redirected cached requests are now served from the cache, without reading freed memory. See [Requests](modules/http-client.md#requests) and [Redirects](modules/http-client.md#redirects).
- **Pooled connections closed by the server as a request arrives** (its idle timeout expiring then): an idempotent request that gets no byte of a response is sent again on a new connection, without consuming the retry budget (RFC 9112 §9.3.1), and so is any request that an HTTP/2 server refused with `GOAWAY` or `REFUSED_STREAM`, `POST` included (RFC 9113 §8.7), as a retry consuming the budget when refused on a new connection. They failed with `connectionClosed`. See [Connections](modules/http-client.md#connections).
- **Timeouts**: `max()` for `requestTimeout` or `inactivityTimeout` no longer fails the request at once. See [Timeouts](modules/http-client.md#timeouts).
- **HTTP/2 uploads waiting for credit** send the `SETTINGS` and `PING` acknowledgements and the `WINDOW_UPDATE` that the frames received meanwhile call for: a server whose credit waits for them, such as one with a `SETTINGS_INITIAL_WINDOW_SIZE` below 65535, closed the connection at its `SETTINGS` timeout. See [HTTP/2](modules/http-client.md#http2).
- **HTTP/2: a response the client rejects** (an invalid field name, a head or trailers above `http2.maxHeaderListSize`, a flow-control violation) fails with `malformedResponse` or `responseTooLarge`: it failed with `connectionClosed`, logged as a reset by the server. See [Error model](modules/http-client.md#error-model).
- **Request headers**: `headerAppendValue()` throws `std::invalid_argument` for `host` (it appended a second host to the header), and a `server` header no longer asserts in debug builds. See [Requests](modules/http-client.md#requests).

#### TLS, server and build

- **HTTP/1.1 over TLS sets `TCP_NODELAY`** under the default `Auto`, as documented (first response in 2.5 ms instead of 43.6). See [Settings](operations/performance.md#settings).
- **Event loop**: a failing `epoll_wait()` stops the server instead of spinning, and an interrupted `sendfile()` is retried at once. See [Stopping](guides/server-lifecycle.md#stopping).
- **Windows**: the loopback socket pairs that wake up the event loops close without leaving connections in `TIME_WAIT`, and their creation is retried: a busy machine, or servers started and stopped in a loop, could run out of ephemeral ports and fail to construct a server (`CreateLocalSocketPair: connect failed`).
- **Observability**: one `http.request` span per request (not one per read), the span of an HTTP/1.1 request left unanswered ends with its connection (it ended when another connection reused it, its duration covering the wait), `http.scheme` is `https` over TLS, built-in logger lines no longer interleave, `MultiHttpServer::stats()` counts kTLS, and streamed responses are recorded with the status sent (always `200` over HTTP/2, a status changed by the response middleware missed over HTTP/1.1), or `500` when cut after their head, and an accepted WebSocket upgrade is recorded with `101` (it was missing from the metrics and the access log, its span ending with the WebSocket connection). See [Request metrics callback](operations/observability.md#request-metrics-callback).
- **Packaging**: installed packages work for their consumers (amc headers, dependencies found by `find_package`), vcpkg features are applied, opentelemetry-cpp ABI v1 is supported and downloaded dependencies are static. See [Install](getting-started/install.md#install) and [opentelemetry-cpp ABI](operations/observability.md#opentelemetry-cpp-abi).

### 1.8.0 Performance

- **TLS**: one system call less per request (5.6% more requests per second over user-space TLS), writes no longer stop after one record, and idle connections release OpenSSL buffers after `TLSConfig::idleBufferReleaseDelay` (1 s): 1.6 GB of heap instead of 4.9 for 100,000 idle HTTP/1.1 connections. See [TLS record I/O](protocols/tls.md#tls-record-io) and [Memory of idle connections](protocols/tls.md#memory-of-idle-connections).
- **System calls**: `TCP_NODELAY` is set once on the listening socket (Linux), and pooled plaintext `HttpClient` requests take 4 instead of 5.
- **Small files**: an HTTP/1.x response with a file (`HttpResponse::file()`, `HttpResponseWriter::file()`) of at most `HttpServerConfig::inlineFileThresholdBytes` (new, 64 KiB) reads it into the buffer of its head, written with it at once. Over plaintext connections, Nagle's algorithm held the file until the client acknowledged the head, up to 40 ms: 64 connections got 1,550 requests per second, now 100,000 to 127,000 up to 16 KiB on one event loop. Over HTTP/2, a streamed file is sent with its HEADERS, as a buffered one. See [Settings](operations/performance.md#settings).
- **Spans**: a sampled `http.request` span costs 90 ns and no event loop allocation once warm (was 1.65 µs and 35 allocations), its export 0.2 allocations (was 26), and unsampled requests cost nothing. See [Spans](operations/observability.md#spans).
- **Async handlers**: 3 allocations instead of 5 per request completing right away, no quadratic time on pipelined requests, and `RequestTask<T>` results need not be default constructible. See [Performance](guides/async-handlers.md#performance).
- **HTTP/2**: Huffman coding 2 to 3 times faster, 8 to 23% fewer server cycles per request, 7% less server CPU on batches of small responses, and `HttpClient` no longer indexes `:path` (26 to 55% less encoding time with distinct paths; `Http2Config::indexRequestPath` restores it). See [HTTP/2](protocols/http2.md) and [HTTP/2 client](modules/http-client.md#http2).
- **`HttpClient` response memory**: over HTTP/1.1, a body of known length grows the receive buffer up to its end only: a response of 1 MiB took 2 MiB, and so did the buffer that the client keeps after it, now 1 MiB and 16 KiB each. See [Responses](modules/http-client.md#responses).
- **Compilation** (Debug libraries, tests and examples): 41% less time with Clang 23, 37% with GCC 13 (24% and 31% from scratch with downloaded dependencies), library objects 71 to 75% smaller. New option `AERONET_PRECOMPILED_HEADERS` for the tests (ON with GCC and Clang). Logging is cheaper too: 0.2 ns filtered out (was 2), 39 ns written (was 81). See [Build configuration](reference/configuration.md#build-products-and-developer-tools).

### 1.8.0 Others

- **Dependencies**: zlib 1.3.2 to 1.4 and zstd 1.5.7 to 1.6.0, which fixes an exposure of uninitialized memory on malformed data (the Conan recipe keeps `zlib/[~1.3]` and `zstd/[~1.5]` until ConanCenter provides them), amc 2.7.0 to 2.8.1 (a failing `shrink_to_fit()` throws `std::bad_alloc` instead of terminating).
- `fullVersionStringView()` / `fullVersionWithRuntime()` report the OpenTelemetry version and the compile-time features.

## [1.7.0] - 2026-10-26

### 1.7.0 Highlights

The most important changes. Upgrade especially if one of these applies to you:

- **Cross-site WebSocket hijacking**: upgrades bypassed request middleware and CORS and accepted any `Origin`. They now go through the middleware and check the origin.
- **Secrets served by the static file handler**: `/.env`, `/.git/config` were served, and symbolic links were followed outside of the root directory.
- **HTTP/2 memory exhaustion**: a 4.5 KB HPACK header block could make the decoder allocate 2.9 GB, and request bodies were only bounded once fully received.
- **Credentials leaked by the HTTP client**: redirects to another origin kept `Authorization` / `Cookie`, and HTTPS to HTTP redirects were followed.
- **Server stalls and crashes**: CONNECT name resolution and OpenTelemetry span export blocked the event loop, a connection arriving while the server stops could crash it, and a write on a connection reset by the peer could raise `SIGPIPE` and terminate the process.
- **TLS**: intermediate certificates were not sent, mTLS sessions never resumed, and an OpenSSL error left by a handler (a forged JWT signature, for instance) could close healthy connections.
- **Use-after-free and data races**: HPACK table eviction, async handlers and `deferWork()` outliving their connection, router or buffers, `MSG_ZEROCOPY` buffers, default OCSP response with SNI certificates, and many races on `stats()`, callbacks and the server lifecycle. The whole test suite now runs clean under ThreadSanitizer (`AERONET_ENABLE_TSAN`).
- **HTTP/1.1 requests received in several reads** were parsed again on each read (`400` with duplicate headers or a query string).
- **Performance**: a large round of HTTP/1.1, HTTP/2, TLS, WebSocket and telemetry work (see Improvements > Performance), and much smaller `HttpResponse` / `HttpRequest` objects.

### 1.7.0 Breaking changes

#### Behavior

- **Static files: hidden files and links leaving the root are no longer served**: with `showHiddenFiles` off (the default), a path segment starting with a dot (`/.env`, `/.git/config`, except `.well-known`), a link resolving outside of the root or to a hidden path (Windows short names included), and anything but regular files and directories are answered `404`. See [Static files](guides/static-files.md#mapping-paths-to-files).
- **WebSocket upgrades go through the request middleware and check the `Origin`**: the CORS policy of the route decides, otherwise only same-origin browsers and clients sending no `Origin` may connect (`403`). Behind a reverse proxy rewriting `Host`, give such routes a CORS policy or forward the browser `Host`. A factory returning `nullptr` refuses the upgrade (`403`). See [WebSocket upgrade handshake](protocols/websocket.md#upgrade-handshake).
- **WebSocket connections have their own idle timeout**: the new `WebSocketConfig::idleTimeout` (60 s, with a ping after half of it, `autoPing`) instead of `keepAliveTimeout`. See [Idle connections](protocols/websocket.md#idle-connections).
- **The `500` answering a throwing handler has no body**: the exception message is only logged.
- **HTTP client redirects keep credentials within their origin and never downgrade to cleartext**, and over HTTP/2 the client no longer adds its `globalHeaders` to each request: a request carries its own headers, as over HTTP/1.1. See [Redirects](modules/http-client.md#redirects).
- **`Accept-Encoding: *;q=0` without `identity` is answered `406`** (RFC 9110 §12.5.3).
- **HTTP/2 requests whose `content-length` does not match their body are reset** with `PROTOCOL_ERROR` (RFC 9113 §8.1.1). See [Request validation](protocols/http2.md#request-validation).
- **`maxDecompressedBytes` bounds the whole decoded body** (chunked and streamed decoding included), and exceeding it is answered `413` (was `400`).
- **Received `Content-Encoding` values are lower-cased** (RFC 9110 §8.4.1). See [Request body decompression](guides/compression.md#request-body-decompression).
- **HTTP/2 streams start with a 1 MiB receive window** (`Http2Config::initialWindowSize`, was 65,535 bytes, about 64 KiB per round trip), for the server and `HttpClient`. See [HTTP/2 configuration](protocols/http2.md#configuration).
- **`maxPerEventReadBytes` is a budget of bytes read plus written per event, and `minReadChunkBytes` the initial read size** of a connection (adaptive afterwards): a client sending small requests for large responses kept its connection served while the others waited.
- **`HttpClient` with `keepAlive = false` sends `Connection: close`** (RFC 9112 §9.6), so that the server closes first.

#### TLS

- **TLS handshakes time out after 10 seconds by default** (`TLSConfig::handshakeTimeout`, 0 to disable). See [Handshake protection](protocols/tls.md#handshake-protection).
- **TLS sessions only resume with session tickets** (the OpenSSL server-side cache is off), accepted for `sessionTickets.lifetime` (24 hours, was 2). See [Session tickets](protocols/tls.md#session-tickets).
- **Stricter TLS configuration validation**: a certificate and key given both as files and in memory, a cipher list with a policy other than `Default`, a maximum version below the minimum, an SNI pattern mapped twice, and `"h2"` in ALPN without HTTP/2 are rejected. `withTlsCertKey()` clears the in-memory credentials.
- **`alpnMustMatch` also rejects a client offering no ALPN protocol** (`no_application_protocol`, counted in `tlsAlpnStrictMismatches`).
- **Malformed TLS credentials throw `std::runtime_error` with the OpenSSL reason** (was `std::bad_alloc`), and an encrypted private key is rejected instead of OpenSSL prompting for its passphrase on the terminal.
- **The `Legacy` cipher policy extends `Compatibility`**: it allowed four RSA CBC ciphers only. Each policy extends the previous one for ECDSA and RSA certificates, with the same TLS 1.3 suites and AEAD ciphers first.
- **HTTP client: an unset `tlsMinVersion` means TLS 1.2**, as on the server.

#### API

- **DogStatsD metrics and `TelemetryContext` counters are sent at `flush()`**: the server and `HttpClient` flush their own, a client or context of your own must call `flush()` periodically. See [Batching and flush](operations/observability.md#batching-and-flush).
- **`RequestTask` coroutines only accept the awaitables they support** (`RequestTaskAwaitable` concept: aeronet awaitables, `std::suspend_always`, `std::suspend_never`); a custom awaitable can declare `using AeronetAwaitableTag = void;`.
- **HTTP client: `responseTooLarge` and `connectionClosed` errors** for oversized responses and HTTP/1.1 responses cut short, `malformedResponse` being left to responses that cannot be parsed or decoded. See [Error model](modules/http-client.md#error-model).
- **`HttpServerConfig::connectAllowlist` is a public field** (was `connectAllowlist()`), and **`MultipartFormData::Part::filename` and `contentType` are `std::string_view`** (`Part::hasFilename()` tells an empty filename apart).
- **Glaze metadata of the configuration objects moved to companion headers** (`<aeronet/tls-config-glaze.hpp>`, `<aeronet/http-server-config-glaze.hpp>`...): code serializing configuration objects with Glaze itself must include `<aeronet/aeronet-config.hpp>` or `<aeronet/http-client-config-glaze.hpp>`. Translation units compiling Glaze went from 149 to 24. See [Serialize configuration objects yourself](modules/json-and-config-files.md#serialize-configuration-objects-yourself).
- **Module and header reorganization** (include paths unchanged): `ConnectionState`, the request pipeline and `Http2ProtocolHandler` moved to `aeronet_server`, `aeronet_http2` is the HTTP/2 protocol core, and a target linking `aeronet_http` or `aeronet_http2` without `aeronet_server` must link `aeronet_tls` / `aeronet_websocket` itself. `WebSocketEndpoint` needs `<aeronet/websocket-endpoint.hpp>`, and the umbrella headers no longer include the HTTP/2 internals.
- **Low-level API changes**: `Transport(fd)`, `PlainTransport(fd)` and `TlsTransport(ssl)` constructors without zerocopy state (the server decides each `MSG_ZEROCOPY` write); `HpackDecoder::decode()` returns `DecodedHeaders` and enforces the header list size limit; `FrameHeader`, `DataFrame` and `HeadersFrame` accessors; `IProtocolHandler::processInput()` without `ConnectionState&`, new `onSweep()` and `hasRequestsInProgress()`.

### 1.7.0 Bug fixes

#### HTTP/1.1 parsing, pipelining and connection close

- **Requests received in several reads are parsed once**: the head was parsed again at each read although parsing modifies it in place, answering `400` with duplicate headers or a query string (and decoding the target twice before 1.6.0). Such requests are also counted once and get a single `100 Continue`.
- **A final response to an expectation no longer stalls the pipelined requests, nor reads a body as a request**: a request announcing a body closes the connection. See [Expect](reference/http-conformance.md#expect).
- **Input left behind a blocked output is always served** (it waited for more client data or the keep-alive timeout when the output drained elsewhere).
- **A response closing a connection before the end of the request reaches the client**: the server shuts down the write side and discards input until the client closes (RFC 9112 §9.6), for at most the new `lingeringCloseTimeout` (5 s). See [Lingering close](guides/server-lifecycle.md#lingering-close).
- **Streamed HTTP/1.1 responses announce every close** with `Connection: close`, like buffered ones.
- **A streaming handler throwing is answered `500`, or its response is signaled incomplete** (HTTP/1.1 connection closed, HTTP/2 stream reset): over HTTP/2 the response was completed with a `200`, over HTTP/1.1 a `500` was written after the bytes sent. Same for a streamed compression failing after the head.

#### CONNECT

- **Target names are resolved off the event loop** (`getaddrinfo` blocked every connection), at most 4 at a time and 256 waiting per server thread (`503` beyond, `504` after `keepAliveTimeout`). See [Name resolution](protocols/connect.md#name-resolution).
- **The `200` of an HTTP/1.1 CONNECT has no content** (its body broke TLS handshakes through the tunnel), **CONNECT to an IPv6 address works**, and **tunnels no longer buffer without limit** (a side stops being read while `maxOutboundBufferBytes` wait for the other). See [Backpressure](protocols/connect.md#backpressure).

#### HTTP/2

- **HPACK: no read of freed memory when a new field takes the name of the entry it evicts** (since 1.5.0), and **a header block can no longer exhaust memory**: `maxHeaderListSize` is enforced while decoding and repeated fields joined once (a 4.5 KB block allocated 2.9 GB, now 17 KB).
- **Request bodies are bounded while received** (`413` as soon as `maxBodyBytes` or the declared `content-length` exceeds it), and **file transfers are bounded in memory** (read ahead only under half of `maxOutboundBufferBytes`: a 1 GiB window loaded the whole file). See [Flow control and memory](protocols/http2.md#flow-control-and-memory).
- **Repeated request fields are combined as over HTTP/1.1** (two values were joined by the letter `O`). See [Header names](guides/requests.md#header-names).
- **Credentials are never indexed (CRIME)**: `authorization`, `proxy-authorization` and `cookie` values shorter than 20 bytes are sent as never-indexed literals (RFC 7541 §7.1.3). See [HTTP/2](protocols/http2.md#protocol-support).
- **HTTP/2 requests go through the request pipeline of HTTP/1.1**: cleartext HTTP/2 skipped the HTTPS redirect, a handler ran before the CORS `403`, trailing slash redirects were `404`, middleware lacked path parameters and metrics, and streaming and error responses skipped the response middleware and CORS headers. See [Handlers](protocols/http2.md#handlers).
- **Frames received on a reset stream are ignored** (RFC 9113 §5.1), their header blocks decoded and their connection credit given back (each DATA got a `RST_STREAM`, and the HPACK state went out of sync), server and client.
- **`readBody()` / `readBodyAsync()` work**, and **HTTP/2 requests know their connection**: `clientAddress()` and the TLS getters dereferenced a null pointer, crashing the server with a metrics callback or an access log.

#### Async handlers and `deferWork()`

- **Request data stays valid while a handler is suspended** (query parameters, `Content-Length` body, path parameter names), the next bytes being left in the socket until it completes.
- **Router updates no longer free the state of suspended handlers**, which are shared with the requests running them.
- **The coroutine frame and the request outlive a closed connection or stream until `deferWork()` completes**: a work function capturing them by reference used freed memory. Destroying the server waits for the work still running, and `deferWork()` no longer terminates the process when no thread can be created.
- **An async handler throwing when called no longer stops the server** (`500` through the response middleware).
- **A response sent before the request body was received no longer loops** (tens of thousands of `401` per second), and **requests pipelined behind an async handler are served right away**.

#### TLS

- **Intermediate certificates are sent** (only the first certificate of a file or PEM was loaded), by the server and by the `HttpClient` mTLS client certificate, and trusted client certificate bundles are fully loaded. See [Certificates](protocols/tls.md#minimal-https-listener).
- **mTLS sessions resume**: no session id context was set, failing every reconnection. See [Mutual TLS](protocols/tls.md#mutual-tls).
- **An OpenSSL error left by other code no longer closes healthy connections** (a JWT check of a forged RS256 signature, which any client can send).
- **A handshake larger than the socket send buffer completes** (the client waited for the rest of a long chain until a timeout).
- **Robustness of the OpenSSL integration**: no exception escapes the ticket and key log callbacks, no crash on allocation failure while setting up a connection with OpenSSL 3.2+, and aeronet builds against OpenSSL 4.
- **Hot reload**: TLS files rotated at the same path (in place, atomic rename, Kubernetes secret `..data` swap) are reloaded by `postConfigUpdate()`, a standalone server keeps its ticket keys across a rebuild, and the default OCSP response is no longer read from freed memory with SNI certificates. See [TLS hot reload](protocols/tls.md#hot-reload-and-failure-behavior).
- **In-memory private keys leave no copy in freed memory** (`TLSConfig` strings, client key PEM, proxy URL, static ticket keys).
- **Smaller fixes**: the handshake rate limiter after a long idle period (32-bit refill wraparound), SNI names with a trailing dot, `handshake_error` for transport errors, `tlsAlpnStrictMismatches` kept across rebuilds, a spurious ticket key warning; HTTP client: no SNI for IP addresses, Windows trusted roots loaded from the `ROOT` store.

#### WebSocket

- **`permessage-deflate` interoperates with browsers**: raw DEFLATE (RFC 7692) instead of the zlib wrapper, negotiated window bits applied, the sync flush marker always inflated with context takeover (the next message failed with `1007`), and `maxMessageSize` applied to the decompressed size. See [Compression](protocols/websocket.md#compression-permessage-deflate).
- **Echoing a compressed message no longer reads freed memory**, and **endpoint factories keep their callbacks when compression is negotiated** (new `WebSocketHandler::enableCompression()`).
- **Frames split across reads are delivered once and intact**, and frames received with the upgrade request are processed right away.
- **Closing**: `closeTimeout` is enforced, the server closes the TCP connection after answering a Close frame (RFC 6455 §7.1.1), a per-route `timeout()` no longer closes the connection, and the factory sees the path parameters.

#### `MSG_ZEROCOPY`

- **Buffers are kept until the kernel no longer reads them**: a close right after a response released buffers the kernel still sent from, so that a client could receive bytes of **another client's response**. Out-of-order completions are counted, and buffers are no longer reallocated or released while sends read them. See [MSG_ZEROCOPY](operations/performance.md#msg_zerocopy).
- **Slow clients receive whole responses**: a connection with sends in flight at `keepAliveTimeout` is closed once they complete, reset only without progress for a whole `keepAliveTimeout`.
- **No more `MSG_ZEROCOPY` on kTLS connections** (each large write failed first).

#### Compression and static files

- **Decoding**: truncated zstd bodies are rejected and multi-frame ones accepted (RFC 8878 §3.1), large gzip and deflate bodies close to `maxDecompressedBytes` are accepted in streaming mode, and data of 4 GiB and more is given to zlib in slices (it was truncated to 32 bits, partially compressed or corrupted).
- **Encoding**: the preference of the codings missing from a partial `preferredFormats` is no longer read uninitialized, gzip and deflate compression no longer aborts above `initialCompressionBufferLimit`, and a moved server keeps compressing with gzip and deflate (zlib binds streams to their address).
- **Static files**: links to directories are served as directories and dangling links answered `404` (were `500` and `503`), and a file sent over user-space TLS stops at the first failed write.
- **HTTP client**: an empty HTTP/1.1 body with a `Content-Encoding` is returned empty.

#### HTTP client

- **HTTP/2: response bodies must match their `content-length`** (`malformedResponse`), and **a response followed by `RST_STREAM(NO_ERROR)` is kept** (RFC 9113 §8.1). See [Error model](modules/http-client.md#error-model).
- **A rejected redirect `Location` no longer corrupts the request**, an invalid absolute path returning `invalidUrl` instead of throwing.
- **Idle connections to origins no longer requested are swept**, at most once per `keepAliveTimeout`.

#### Server lifecycle, configuration updates and data races

- **A failed config update leaves the server running with its previous configuration**: each update is applied atomically, the error logged, and a failed TLS reload is retried at the next update (an invalid certificate or unopenable access log stopped the server).
- **Lowering `maxHeaderBytes` or `maxBodyBytes` at runtime no longer stops a server with routes**: a per-route limit above the server one is capped to it. See [Per-route options](guides/routing.md#per-route-options).
- **`headerReadTimeout` only applies to HTTP/1.1 request heads**, for every request of a keep-alive connection (it closed HTTP/2 connections and tunnels with a `408`), and changing timeouts at runtime applies cleanly. See [Limits and timeouts](guides/requests.md#limits-and-timeouts) and [Updating a running server](guides/server-lifecycle.md#updating-a-running-server).
- **Lifecycle**: `MultiHttpServer::run()` no longer hangs on an early `beginDrain()` or when no worker starts, `beginDrain()` no longer turns a concurrent `stop()` back into a drain, `stop()` no longer tears down an event loop run by another thread nor terminates the process when called from a handler, a connection arriving while the server stops no longer crashes it, and the ephemeral port of a stopped server stays reserved (Linux, `reusePort`).
- **A client leaving in the middle of a file transfer no longer stalls later connections** reusing its state (macOS).
- **No more `SIGPIPE` on connections reset by the peer (Linux)**: plain sockets use `MSG_NOSIGNAL`, and the event loop (and `HttpClient` during TLS and file exchanges) keeps `SIGPIPE` blocked in its thread, the process-wide disposition untouched.
- **Data races found with ThreadSanitizer** (the whole suite runs clean with the new `AERONET_ENABLE_TSAN`): `stats()` from any thread, callback setters, `postConfigUpdate()`, router updates and `MultiHttpServer` start / stop races, logging from the signal handler, `beginDrain()`, and OpenSSL ex data indexes during static initialization.

#### Telemetry and metrics

- **OpenTelemetry span export no longer blocks the event loop**: spans are exported in batches by a background thread (each span was a synchronous OTLP POST, up to the 10 s exporter timeout).
- **`aeronet.bytes.read` counts every socket read**, and **`RequestMetrics::reusedConnection` is `false` for the first request of a connection**. See [Observability](operations/observability.md).

#### Platforms and build

- **Windows**: files can be sent several times (`TransmitFile` shared the file position), and read and write lengths above the Winsock limits are clamped.
- **macOS: an interest dropped from a watched socket is no longer reported** (`HttpClient` busy-polled).
- **Shared library builds link with every feature** (brotli was used without being linked), with `-z defs` on Linux.
- **Glaze builds with CMake 3.28 to 3.30 again**. See [Glaze with CMake older than 3.31](getting-started/install.md#glaze-with-cmake-older-than-331).

### 1.7.0 Improvements

#### New features and configuration

- **HTTP client streams response bodies** to a `ResponseBodySink` (`request(request, sink)`, `get(url, sink)`), de-chunked and decoded, one read in memory at a time. See [Streaming response bodies](modules/http-client.md#streaming-response-bodies).
- **`HttpClientConfig` loads from JSON and YAML files** (`LoadClientConfig()`, `aeronet-config-dump --client`), the configuration objects being reflected by Glaze member by member. See [Client configuration files](modules/json-and-config-files.md#client-configuration-files).
- **New `HttpClientConfig::inactivityTimeout`** (60 s): a stalled long download fails fast. See [Timeouts](modules/http-client.md#timeouts).
- **The HTTP client keeps its HTTP/2 connection when only a stream fails**, resetting that stream only. See [HTTP/2](modules/http-client.md#http2).
- **New `HttpClient::releaseUnusedMemory()`**, and **`HttpRequestView::tlsPeerSubject()`** to authorize mTLS clients. See [Mutual TLS](protocols/tls.md#mutual-tls).
- **TLS servers select ChaCha20-Poly1305 for clients preferring it** (`SSL_OP_PRIORITIZE_CHACHA`).
- **Messages**: `headerRemoveAllLines(name)` in a single pass, `deferWork()` accepts `void`, non default constructible and move-only results, `bodyInlineAppend()` appends to moved and static bodies, and constructors, `makeResponse()` and `makeRequest()` move owned bodies (`std::string&&`, vectors, `std::unique_ptr` buffers) instead of copying. See [Bodies](guides/responses.md#bodies) and [Building a response](guides/responses.md#building-a-response).
- **New zerocopy `ServerStats` counters**, and `Http2Config::maxRecycledRequests` (8).
- **A documentation site replaces `docs/FEATURES.md`**, with guides, protocol, module, reference and operations pages. See the [documentation site](index.md).

#### Performance

Benchmarks are in `benchmarks/internal/` (Release builds, A/B against 1.6.0 unless stated).

- **HTTP/1.1 server I/O**: adaptive read size from `minReadChunkBytes` (4 KiB) up to 256 KiB instead of the whole budget per connection, one read system call per request instead of two, `recv()` / `send()` / `sendmsg()`, idle keep-alive connections without input buffer, no wakeup system calls for deferred input, cheaper keep-alive bookkeeping and `Accept-Encoding` negotiation, pipelined requests answered by a single write (2.7 to 9 times faster batches, no 40 ms delayed ACK stalls), `TCP_CORK` only for flushes of several writes, and output waiting for a slow reader no longer copied (10-13% less CPU when streaming to a slow reader). See [Performance](operations/performance.md#how-a-request-is-served).
- **Smaller messages**: `sizeof(HttpResponse)` goes from 112 to 48 bytes, `sizeof(HttpRequest)` from 120 to 56 (a response move is 25-39% faster), and small `RawChars` / `RawBytes` grow by `malloc` + copy instead of `realloc`.
- **HTTP/2**: uploads allocated at once from their `content-length` (19-22% more requests/s on h2c), moved and static bodies sent without copy, no output buffer allocation per response (1 KiB batches 28-36% faster), faster request heads (a GET 14 to 33% faster), fewer indexed fields in responses (3.5 times faster encoding of three of them, as nghttp2), and faster frame parsing.
- **TLS and zerocopy**: read ahead and full records for gather writes (25% more requests/s for 176 KiB HTTP/2 uploads over TLS, 28 system calls instead of 74), and cheaper, adaptive `MSG_ZEROCOPY`. See [TLS record I/O](protocols/tls.md#tls-record-io) and [MSG_ZEROCOPY](operations/performance.md#msg_zerocopy).
- **WebSocket**: SIMD UTF-8 validation (25 GB/s with AVX2, 8 to 23 times faster for non-ASCII text, NEON too), unmasking in the same pass, large and compressed messages written without copy, zlib streams shared per event loop without context takeover (64 KiB echoes 77k to 116k messages/s, peak memory 103 MB to 20 MB with 384 connections). See [Callbacks](protocols/websocket.md#callbacks).
- **Telemetry batched**: counters summed in memory and exported at each maintenance tick, DogStatsD lines packed up to 8 KiB per datagram (the DogStatsD metrics of an HTTP/2 request take 0.58 µs instead of 7.6 µs). See [Batching and flush](operations/observability.md#batching-and-flush).

#### Build and tooling

- **New `AERONET_ENABLE_TSAN` option** (ThreadSanitizer builds).
- **Lighter development builds**: `AERONET_COMPACT_DEBUG_INFO` (split and compressed debug info, Debug test executables ~3.5 times smaller), and shared library builds no longer relink the executables when only a library implementation changed.
- **New `AERONET_UNITY_BUILD` option**: compilation CPU time of the libraries divided by 4 to 6 in Release. See the [unity build recipe](reference/configuration.md#unity-build).
- **Fetched dependencies only build what aeronet links** (`EXCLUDE_FROM_ALL`).

### 1.7.0 Others

- **Bumped opentelemetry-cpp from 1.29.0 to 1.30.0**.
- **`SingleHttpServer` split into components** (connection I/O, maintenance, HTTP/1.1 pipeline, TLS acceptor) without virtual calls nor measurable cost, and the callback types are available from `<aeronet/server-callbacks.hpp>`. See [Server architecture](development/server-architecture.md).
- **Internal callbacks are function pointers instead of `std::function`**: `HttpRequestView` is 24 bytes smaller, and `router()` no longer allocates. `RouterUpdateProxy::Dispatcher` is no longer public.

## [1.6.0] - 2026-10-03

### 1.6.0 Breaking changes

- **Header and trailer names are stored in lower-case** (`HttpRequest`, `HttpResponse`, `HttpResponseWriter`, client responses, views, iterators, HTTP/1.x serialization). Every API taking one name (`hasHeader`, `headerValue*`, `header`, `headerAddLine`, `headerAppendValue`, `headerRemove*`, `hasTrailer`, `trailerValue*`, `trailerAddLine`) takes a `LowerAsciiKey`: uppercase literals fail to compile and dynamic keys must be normalized first. Title-case field names are no longer preserved on HTTP/1.x (lower-case is valid in HTTP/1.x and required by HTTP/2). Empty header names are rejected.
- **Safer defaults, `0` no longer means "unlimited"**:
  - `StaticFileConfig::maxMultipartRanges`: `0` now rejects every range query with `416`;
  - `Http2Config::maxStreamsPerConnection`: default `1000000`;
  - `DecompressionConfig::maxCompressedBytes`: default `128 MiB`, and `maxExpansionRatio`: default `1000.0`;
  - `DecompressionConfig::streamingDecompressionThresholdBytes = 0` now streams every body (it used to mean aggregated mode);
  - `HttpServerConfig::zerocopyMinBytes` cannot be `0` (`10 KB` or more recommended).
- **TLS 1.2 or newer by default**: TLS 1.0 and 1.1 handshakes are refused unless `TLSConfig::minVersion` is set explicitly.
- **HTTP methods are case-sensitive** (RFC 9110 §9.1): `get` or `GeT` is an unknown method answered `501` (and a denied CORS preflight). Accepting them allowed bypassing intermediary rules written for the exact method name.
- **API**:
  - `StaticFileConfig` and `DecompressionConfig` field order changed (`decoderChunkSize` is a `uint32_t` and the second field of `DecompressionConfig`): check aggregate initializations;
  - `CorsPolicy::PreflightResult::response` is a `std::optional<HttpResponse>`, only set when the preflight is allowed;
  - `InMemoryTokenBucketRateLimitStore` has no default constructor: `explicit InMemoryTokenBucketRateLimitStore(uint8_t nbShards)`;
  - `RetryConfig::retryStatuses` is a set-like container;
  - `MiddlewareResult::Decision` was removed;
  - `HttpClientConfig::validate()` rejects nonsensical timeouts and retry settings (`std::invalid_argument`);
  - `Http2Config::enablePush` and `enableH2cUpgrade` are deprecated and have no effect (kept so that existing code and configuration files compile and load).

### 1.6.0 Bug Fixes

- **Zerocopy: closing a connection no longer releases buffers the kernel still sends**: with `MSG_ZEROCOPY` (`Opportunistic` by default, for responses of at least `zerocopyMinBytes` to non-loopback peers), a connection closed right after its response released buffers the kernel still sent or retransmitted from, so once reused a client could receive bytes of another client's response. A graceful close now waits for the sends to complete, and a forced close with sends in flight resets the connection so that the kernel drops them.
- **A client that stops reading no longer blocks the server**: unsent HTTP/1.1 output now waits for the write-readiness event instead of being retried, so a single client not reading a large or streamed response no longer stalls every connection of its server thread. Later responses and chunks queue behind it (a streaming `writeBody()` returns false once `maxOutboundBufferBytes` is exceeded).
- **Strict HTTP/1 parsing** (several found with the [HTTP Garden](https://github.com/narfindustries/http-garden) payloads):
  - a bare CR in a request head is rejected immediately with `400`;
  - chunked bodies: an empty chunk size and control characters (bare LF) in chunk extensions get `400`, a chunk size over 64 bits no longer wraps around to `0` (which ended the body early and let the following bytes be parsed as another request) and gets `413`, and a `Content-Length` close to `SIZE_MAX` no longer overflows;
  - request-targets are validated: control characters are rejected (also in HTTP/2 `:path`), only origin-form, absolute-form, authority-form (`CONNECT`) and asterisk-form (`OPTIONS`) are accepted, and a decoded `%00` in the path is rejected (all `400`);
  - `Connection: close` is honored anywhere in the `Connection` list (RFC 9110 §7.6.1), and an HTTP/1.0 connection is only kept alive with an explicit `keep-alive`;
  - the client validates header names and values of HTTP/1.1 responses, and `HttpClientConfig::maxResponseBytes` counts header bytes as well as the body;
  - HTTP/2 field values with leading or trailing whitespace are rejected as malformed (RFC 9113 §8.2.1).
- **Injection**: replacing a header with `header()` (also used by `location()`) did not validate the value and `reason()` accepted any character, so CR/LF could split the response (both now throw `std::invalid_argument`). `%00` / `%1F` in query strings, the internal separators of decoded parameters, stay encoded (`?a=1%00admin%1Ftrue` could inject a second parameter). `headerAppendValue()` validates the value and separator, and header or trailer values with surrounding whitespace are trimmed or rejected consistently (`trailerAddLine`, concatenated headers in `HttpResponse` constructors).
- **Trailing slash redirects no longer stop the server**: with `TrailingSlashPolicy::Redirect`, a path such as `/users/a%0d%0a/` matching a parameterized route copied CR/LF into `Location` and the resulting exception escaped the event loop. The path is now percent-encoded.
- **HTTP/2**:
  - request bodies no longer stall when a peer (h2load) advertises a large initial window: new streams used the peer's setting for both directions, so the server sent no `WINDOW_UPDATE`;
  - `Http2Config::enablePush = true` made the server advertise `SETTINGS_ENABLE_PUSH = 1`, which RFC 9113 §6.5.2 forbids and curl answers by closing the connection: servers and clients now always advertise `0`, and the client treats a server advertising `1` as `PROTOCOL_ERROR`;
  - cleartext `Upgrade: h2c` requests are answered over HTTP/1.1 instead of hanging (deprecated mechanism, RFC 9113 §3.1; prior-knowledge cleartext HTTP/2 remains available through `Http2Config::enableH2c`);
  - async handlers now resume on prior-knowledge h2c connections (the connection was not flagged as HTTP/2);
  - the HTTP/2 TLS client reuses pooled connections with pending control frames (`WINDOW_UPDATE`) instead of reconnecting.
- **Server**:
  - HTTP/1.1 `CONNECT` no longer stalls on the first tunnel bytes buffered with the head;
  - static file ranges follow RFC 9110 (case-insensitive units, ignored on `HEAD`, multipart parts in request order, malformed and unsatisfiable ranges distinguished);
  - `beginDrain()` is no longer lost when called while a server is still starting up (it waits for the startup, and the deadline uses a fresh clock);
  - an exception in a streaming handler returns `500`, and streaming handlers are no longer called for HTTP/1.0 requests;
  - CORS request header names (`Access-Control-Request-Headers`) are matched case-insensitively, as browsers send them lower-cased (names given to `allowRequestHeader()` / `exposeHeader()` are deduplicated case-insensitively);
  - a throwing `startDetachedAndStopWhen()` / `startDetachedWithStopToken()` predicate no longer crashes on Windows, and a data race in `AsyncHandle::stop()` / lifecycle state is fixed (ThreadSanitizer).
- **`HttpMessage` consistency**:
  - body headers stay consistent when an empty `file()` body is replaced, when a body is replaced by a directly compressed one (`Content-Encoding` was lost), and when headers are added during direct compression (they were overwritten by the final `Content-Length`);
  - `Content-Type`, `Content-Length` and `Content-Encoding` can no longer be modified through the generic `headerAppendValue` / `headerRemoveValue` (same rules as `header`, `headerAddLine`, `headerRemoveLine`);
  - `headerRemoveValue` trims the value and no longer corrupts headers when removing an empty token (`"a, b"` became `"ab"`);
  - `Content-Type` values as short as `a/b` are accepted by all body setters and in client responses, and replacing a `Content-Type` containing `:` wrote at a wrong position;
  - streaming `HttpResponseWriter::file()` sends a single `Content-Type`, and `HttpResponseWriter` throws on an invalid `Content-Type`.
- **Memory safety**: possible out-of-bounds write in direct compression finalization, out-of-bounds read when removing a captured or file body with a user `Content-Encoding`, and a moved `HttpClient` (or `SingleHttpServer` with DogStatsD) reading the freed configuration of the moved-from object.
- **Client**: a request deadline wins over socket readiness arriving after it (`HttpClientErrc::timeout`).
- **Builds**: fixed compilation with `AERONET_ENABLE_HTTP2=OFF` and `AERONET_ENABLE_WEBSOCKET=ON`, with `AERONET_ENABLE_HTTP2=ON` and `AERONET_ENABLE_HTTP_CLIENT=OFF`, and in Release without `AERONET_ENABLE_TEST_HOOKS`.

### 1.6.0 Improvements

- **Bounded deferred output and zerocopy retention**: `maxOutboundBufferBytes` now covers HTTP/2 queued frames and flow-control-deferred in-memory responses. HTTP/2 pauses input at the output high-water mark, refuses new streams when the connection budget is exhausted, answers `503` for fixed responses that cannot fit, and resets streaming responses exceeding the new `Http2Config::maxStreamPendingBytes`. The new `maxZerocopyPendingBytes` ceiling stops using zerocopy on a connection before another retained payload would cross it (sends already in flight stay tracked until completion).
- **Advanced TLS operations and hardening**: passive stapling of cached DER OCSP responses (globally or per SNI certificate), client certificate validation with PEM / DER CRLs or an application revocation hook, NSS key log in debug builds only, server cipher preference, renegotiation disabled where supported, SNI wildcards matching a single label, and scrubbing of private keys and session ticket keys on replacement or destruction.
- **Labeled HTTP/2 telemetry**: metric calls accept non-owning per-measurement label spans (OpenTelemetry attributes, DogStatsD tags). HTTP/2 reports frame counts and bytes by direction and type, stream lifecycle, request duration and body size, HPACK block sizes and compression ratios.
- **HTTP/2 performance**: adaptive outbound batching (small responses share the output buffer so TLS encrypts a batch in one write, larger payloads are gather-written without recopy), receive-window replenishment batched at a half-window low-water mark, a lazily built hash index for enlarged HPACK dynamic tables (lookups from 109 / 395 ns to about 9 ns at 16 / 64 KiB), and `Http2Connection` shrunk from 728 to 524 bytes.
- **Server performance**: `Date` header cached per reactor (about 0.6 ns instead of 35 ns), transport dispatch without vtables or allocation for plain connections, header lookups without case folding on every comparison, CRLF search through libc `memchr`, lock-sharded rate limiter, fewer copies in the WebSocket upgrade and for a large first `HttpResponseWriter` chunk, no more `Http2Stream` push states.
- **Client performance**: zero-copy hand-off of HTTP/1.1 response bodies, HTTP/2 file uploads without a scratch copy (a file shorter than declared fails with `HttpClientErrc::writeError`), single-pass cache pruning, and a poll timeout adapted to request timeouts under 25 ms.
- **New settings and behaviors**: `Http2Config::maxPriorityTreeDepth` is enforced (deeper or cyclic dependencies clamp to the root), `AccessLogConfig::flushThresholdInBytes` (8192), `HttpClientConfig::minReadChunkBytes` (16 KB), `HttpClientConfig::cache.maxRequestSize`, `CompressionConfig::useLeadingZeroesInContentLength` (padding is now leading zeroes instead of trailing spaces), `Http2Config::sendContentLengthHeader` (default `true`), `HttpClient` is copyable, built-in error responses include the global headers, and HTTP/1.x requests with a higher minor version (e.g. `HTTP/1.3`) are served as HTTP/1.1 instead of `505`.

### 1.6.0 Others

- AddressSanitizer is no longer on by default in Debug builds: set `AERONET_ENABLE_ASAN=1`.
- The server can be left out of the build with `-D AERONET_ENABLE_HTTP_SERVER=OFF` (client only).
- Each configuration object's Glaze adapter moved into its own header; `zstd.h` and `brotli/encode.h` removed from internal headers; `aeronet/version.hpp` added to `aeronet-client.hpp`.
- Unknown HTTP/2 `SETTINGS` ids are logged at debug level.
- glaze 8.1.0 to 8.4.0, opentelemetry-cpp 1.28.0 to 1.29.0.

## [1.5.0] - 2026-08-20

### 1.5.0 Breaking changes

- **HTTP CONNECT tunneling is disabled by default**: an empty `HttpServerConfig::connectAllowlist` rejects every target with `403`, closing an unauthenticated SSRF / open proxy in default configurations (HTTP/1.1 and HTTP/2). Configure trusted hosts with `withConnectAllowlist()` (or the `connectAllowlist` setting); `["*"]` restores the previous unrestricted behavior, loopback, private-network and cloud metadata targets included.
- **Lower-case keys for header and trailer lookups on `HttpRequestView`**: `headerValue`, `headerValueOrEmpty`, `trailerValue`, `trailerValueOrEmpty`, `hasHeader` and `hasTrailer` take a `LowerAsciiKey` (`headerValue("Host")` no longer compiles, `headerValue("host")` does). `headers()` and `trailers()` return a case-sensitive map with lower-case keys (`find("X-Header")` can no longer match).
- **`http::Connection`, `http::ContentType`, `http::Host`... are `LowerAsciiKey`** instead of `std::string_view` (validated at compile time). Implicit conversion back keeps typical code unchanged; `*Sep` formatting constants stay `std::string_view`.
- **`File::Identity` is private and `File::identity()` is replaced by `File::appendIdentityData(char*)`** (buffer of at least `File::kIdentitySize` bytes).
- Global header values must be trimmed of OWS.

### 1.5.0 Bug Fixes

- **Async handlers: heap-use-after-free when a connection closed during a long `deferWork()`**: the keep-alive sweep could free the connection while background work ran, which then wrote its result into freed memory. The worker no longer touches the request or coroutine frame (state co-owned through a `shared_ptr`), connections with an active async handler are excluded from the keep-alive sweep, and a per-connection generation token prevents a stale completion from resuming another connection that reused the same fd (HTTP/1.x and HTTP/2).
- **A handler slower than `keepAliveTimeout` no longer gets its own response swept as idle**: the idle window now restarts when the work completes, and active HTTP/2 streams (including those waiting for flow-control credit) are excluded from keep-alive reaping. Clients used to get a `200` with fewer bytes than `content-length`.
- **Stricter request validation**:
  - HTTP/1.1 requests without `Host` get `400` (RFC 9112 §3.2);
  - HTTP/1.1 field names must be valid tokens and values must not contain NUL, bare CR or bare LF;
  - HTTP/2 field names with uppercase or invalid bytes and values with NUL/CR/LF are rejected (RFC 9113 §8.2.1);
  - malformed HTTP/2 pseudo-header sections (duplicate, misordered, undefined, response-only, missing, invalid CONNECT shapes) reset the stream with `PROTOCOL_ERROR` without closing the connection (field sections are still decoded in full to keep HPACK in sync); unsupported extension methods return `501` instead of being dispatched as `GET`;
  - `Http2Config::maxHeaderListSize` is enforced on decoded headers and trailers (`ENHANCE_YOUR_CALM`).
- **HPACK dynamic table desynchronization**: entries are added on incremental indexing even when the header is rejected as malformed (RFC 9113 §4.3).
- **Startup, shutdown and lifecycle**: route updates submitted while a server was starting could race the router (a synchronized `Starting` state now queues them), and predicate or stop-token shutdown between event-loop iterations could leave the listener open without an event loop (intermittent 10 s Windows CI stalls).
- **Client**: heap-buffer-overflow when adding a header to a body-less request built with reserved capacity (`makeRequest(additionalCapacity, method, url)`).
- **macOS**: `EventLoop::add()` no longer masks a failed filter registration (each filter's result is checked with `EV_RECEIPT`).

### 1.5.0 Improvements

- **Router**: literal-route slots store compact side-table indices and `RoutingResult` references immutable route metadata (96 to 48 bytes, `Router::match` 39% smaller, about 45% lower median latency for literal hits).
- **HTTP/1.1 client responses**: completed chunked and decompressed bodies transfer suitably sized scratch allocations into `HttpResponse` (256 KiB chunked parse about 39% faster), and parsing is one stricter forward pass with SIMD CRLF search (25% faster for 1 KiB chunks, 68% for 16-byte chunks). The client rejects bare-LF framing, like the server.
- **HPACK**: smaller Huffman lookup table with correct padding handling, collision-free perfect hash for the static table and cheaper dynamic table insertion and eviction (up to 46% faster decoding, 30% faster round trips, 63% faster static lookups).
- **Request parsing**: faster header line parsing (about 40% for typical browser headers, 30% for API proxy headers), faster case-insensitive hashing and method parsing (10% for few headers, up to 23% for many), faster MIME lookup (about 40%), custom `WriteInt` instead of `std::to_chars`, and lookups normalized to lower case.
- The 16-setting limit of `SETTINGS` frames was removed (the spec has none).
- New MkDocs Material documentation site (GitHub Pages, with the live benchmark dashboards) and a benchmark profiling workflow (`scripts/profile_benchmark.sh`, flamegraphs).
- Harmless MSVC and GCC warnings fixed in `ndigits.hpp`; internal `<aeronet/stringconv.hpp>` removed. glaze bumped to 8.1.0.

## [1.4.1] - 2026-07-25

- **Fix compilation with OpenSSL**: CMake did not export the `aeronet_tls` static library publicly.
- **HTTP client: HTTPS verification on minimal Linux images**: with no explicit CA and peer verification on, the client relied only on OpenSSL's compiled-in default directory, often absent from minimal containers, so every handshake failed. It now also probes well-known CA locations (e.g. `/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`) when `SSL_CERT_FILE` / `SSL_CERT_DIR` are not set.
- New `HttpClient::makeRequest(std::size_t additionalCapacity, std::string_view method, std::string_view url)` to add headers before the body without reallocation.

## [1.4.0] - 2026-07-23

### 1.4.0 Breaking changes

- **`HttpRequest` renamed `HttpRequestView`** (non-owning). `HttpRequest` is now an owning type used by the `HttpClient` API to build a request, mirroring `HttpResponse`.
- HTTP/2-specific `HttpRequestView` APIs (`isHttp2()`, `streamId()`, `scheme()`, `authority()`) are only compiled with `AERONET_ENABLE_HTTP2`.
- JSON/YAML helpers (`HttpResponse::bodyJson` / `bodyYaml`, `HttpRequestView::bodyAs` / `bodyAsYaml`) need `<aeronet/http-json.hpp>` (the `<aeronet/aeronet.hpp>` umbrella is unaffected), and `aeronet::log` needs `<aeronet/log.hpp>`: Glaze and spdlog no longer leak into core headers.

### 1.4.0 New features

- **HTTP client (`HttpClient`, `AERONET_ENABLE_HTTP_CLIENT`)**: a synchronous client built on aeronet's own transport and event loop, speaking HTTP/1.1 and HTTP/2 (HPACK and frame codecs shared with the server; `HttpClientConfig::httpVersion` `Auto` / `Http2` / `Http1_1`, ALPN over TLS, prior-knowledge h2c). It provides HTTPS (peer and hostname verification, TLS bounds, custom CA, ciphers, mTLS), per-origin keep-alive pooling, redirect following, a retry policy with backoff, transparent compression and decompression, request trailers, request bodies streamed from a file (`HttpRequest::file()`), cleartext forward proxy (`withProxy`, `CONNECT` tunnel for HTTPS origins) and an opt-in response cache (`withCache`). Requests return an `HttpClientResult` (`std::expected<HttpResponse, HttpClientErrc>`). A client is not thread-safe (one per thread).
- **JWT module (`aeronet_jwt`, `AERONET_ENABLE_JWT`)**: sign and verify JWS tokens (RFC 7519; HMAC, RSA, PS, ECDSA, EdDSA) over OpenSSL, with claim validation (`exp`, `nbf`, `iss`, `aud`, `sub`, leeway, injectable clock), JWK/JWKS parsing with `kid` selection, `alg:none` always rejected, algorithm-family anti-confusion and constant-time HMAC. Exception-free, JWE out of scope, plus a `base64url` codec. See the [JWT guide](modules/jwt.md).
- **HTTP to HTTPS redirect**: `HttpServerConfig::withHttpsRedirect(targetHttpsPort = 443, statusCode = 301)` answers every plaintext request with a redirect built from the `Host` header (path and query re-encoded, `400` without `Host`). Not combinable with `tls.enabled` on the same listener.
- **Rate-limiting middleware**: `RateLimitRequestMiddlewareBuilder` with configurable client keys (peer address, `X-Forwarded-For`, custom header or extractor), an in-memory token bucket (`429` with `Retry-After`), global or per-route / per-group installation, and an optional Redis sliding-window contract.
- **Dedicated probe listener for `MultiHttpServer`**: `BuiltinProbesConfig::withDedicatedPort(port)` serves `/livez`, `/readyz` and `/startupz` from a separate event loop, with heartbeat-based liveness (unhealthy only when every worker's heartbeat is stale beyond `livenessStaleThreshold`, 10 s by default). See the [Kubernetes guide](operations/kubernetes.md#isolating-probes-on-a-dedicated-port).
- `HttpRequestView::clientAddress()` (HTTP/1.1 and HTTP/2) and **HTTP/2 request trailers** (`trailers()` / `trailerValueOrEmpty()`; pseudo-header fields in trailers, or a trailing block not ending the stream, reset the stream).

### 1.4.0 Bug fixes

- Request trailers could leak across keep-alive requests (the trailer length was not reset for non-chunked bodies).
- HTTP/2: responses larger than the peer's flow-control window never completed (the remainder is now deferred and flushed as `WINDOW_UPDATE`s arrive, trailers included); active-stream accounting leaked for responses completed outside frame processing (eventually `Max concurrent streams exceeded`); field values with trailing whitespace, rejected by nghttp2 / curl (RFC 9113 §8.2.1), are now trimmed before HPACK encoding.
- TLS: large responses could be truncated by one 16 KiB record when a fatal error left on the shared OpenSSL error queue was misclassified against the next connection; `requireClientCert` was silently ignored when `requestClientCert=false` (the invariant is now enforced on every configuration path).
- HTTP/1.1: empty-body responses omitted `Content-Length` (defeating keep-alive; `Content-Length: 0` is now synthesized where allowed), and the status line omitted the mandatory SP before an empty reason phrase (`HTTP/1.1 200 \r\n`).
- `bodyAs<T>()` / `bodyAsYaml<T>()` could over-read a non-null-terminated body, a stale poll event could crash on macOS (out-of-range fd), a Debug-only compile error in `fullVersionStringView()` was fixed, and built-in server error bodies carry a `Content-Type`.

### 1.4.0 Improvements

- Lower compile-time footprint of core headers (Glaze and spdlog moved out), `aeronet` split into `aeronet_server`, `aeronet_client` and an `aeronet` umbrella target.
- Static files: per-file `ETag` / `Last-Modified` / `Content-Type` fragments are precomputed and validated on size and mtime (`StaticFileConfig::headerCacheCapacity`, 1024 by default, O(1) LRU).
- Faster `CaseInsensitiveEqual` (16 bytes at a time with SSE2 / NEON, 35-57% on strings of 16 bytes or more) and small `Copy` / `Append` (about 1.5x on a realistic mix); better HPACK reserve.
- `HttpServerConfig::nbThreads` narrowed to `std::uint16_t`; status line limit raised from 64 KiB to 16 MiB and `reason` limit from 1024 to 65522; scripted HTTP/2 client benchmarks (vs libcurl, `h2c` and `h2`-TLS) added to CI.

## [1.3.0] - 2026-06-01

### 1.3.0 New features

- **Route parameter constraints**: `{name:pattern}` (e.g. `/users/{id:[0-9]+}`), compiled at registration, with a fast matcher for character classes and a `std::regex` fallback.
- **Route groups** (`RouteGroup` via `Router::group(prefix)`): non-owning prefix proxies sharing configuration, CORS policy and middleware, nestable with inheritance.
- **Per-route configuration**: `requestTimeout` (`408`, per-stream on HTTP/2), `maxBodyBytes` (`413`) and `maxHeaderBytes` (`431`), through `PathEntryConfig` or the chainable `.timeout()`, `.maxBodyBytes()`, `.maxHeaderBytes()`.
- **Configuration from YAML / JSON files** with `AERONET_ENABLE_GLAZE` (`SingleHttpServer` and `MultiHttpServer` constructors taking a path).
- **Structured access logging** (`HttpServerConfig::accessLog`): `clf` or `json`, sinks `none`, `stdout`, `file`, optional `X-Forwarded-For`, independent from spdlog.
- **Event loop**: adaptive poll timeout (`pollIntervalMinFactor` / `pollIntervalMaxFactor`, `withPollIntervalFactors()`), intrusive min-heap keep-alive deadline queue (no scan of every connection per tick), and `HttpServerConfig::maxAcceptBatchSize` (64) against connection-burst starvation.
- **Deterministic network fault injection** test infrastructure (`FaultPolicy`, `TestPipe`, `FaultInjectingTransport`, compile-time gated by `AERONET_ENABLE_TEST_HOOKS`).

### 1.3.0 Bug fixes

- `flat_hash_map::erase(iterator)` returned the wrong iterator when a colliding entry was relocated (erase-while-iterating could skip entries).
- HTTP/1.1 parser header boundary off-by-one when the buffer ended exactly at a header CRLF (assertion or corrupted state).
- WebSocket `processInput()` over-erased the input buffer when carry-over input existed.
- Connection stalls: a `maxPerEventReadBytes` cut leaving data in the TCP buffer never raised another edge-triggered event (partially read fds are now re-processed next iteration), and a tunnel hung when `epoll_ctl(EPOLL_CTL_MOD)` failed.
- `minReadChunkBytes` is honored as the actual read size; HTTP/2 admits peer-initiated streams against the local `SETTINGS_MAX_CONCURRENT_STREAMS`; no empty `HEADERS` frame for deferred file sends without trailers.

### 1.3.0 Breaking changes

- `HttpServerConfig::maxHeaderBytes` (and `withMaxHeaderBytes()`) is a `std::uint32_t` (was `std::size_t`).
- `HttpServerConfig::maxPerEventReadBytes` must be `> 0` (`std::numeric_limits<uint32_t>::max()` approximates unlimited) and defaults to `128 KiB` instead of unlimited, for fairness.

### 1.3.0 Improvements

- HPACK: hash lookup in the static table (about 33.5% on `BM_HpackFindHeader`) and reuse of evicted-entry buffers in the dynamic table (about 46.9% on encode, 19.9% on round trips).
- Fewer allocations and copies: WebSocket frame building, `HttpResponseWriter` compression buffer reuse, HTTP/2 per-stream map consolidation, async handler state allocated only for connections using them.
- Backpressure rejects extra response chunks immediately once `maxOutboundBufferBytes` marks a connection for drain.
- WebSocket benchmarks (k6: echo, mix, ping-pong, churn, compression, against uWebSockets and Drogon) added to CI.

## [1.2.0] - 2026-03-23

`aeronet` now also runs on **macOS** (kqueue backend) and **Windows** (WSAPoll backend).

### 1.2.0 Breaking changes

- `HttpServerConfig::tcpNoDelay` is an enum with an `Auto` mode (default: `TCP_NODELAY` for HTTP/2 over TLS only). `withTcpNoDelay()` is unchanged.

### 1.2.0 New features

- **HTTP/2 `CONNECT` tunneling** (RFC 7540 §8.3): per-stream bidirectional tunnels, allowlist enforcement, cleanup on reset or close.
- **Truly asynchronous HTTP/2 handlers**: `co_await req.deferWork(...)` suspends per stream (HTTP/2 used to drain async handlers synchronously, blocking the whole connection).
- **Multi-range responses** (`multipart/byteranges`, RFC 7233): ranges sorted and coalesced, bounded by `maxMultipartRanges` and `maxMultipartBodySize`.
- `StreamingHandler` supports HTTP/2.

### 1.2.0 Bug fixes

- HTTP/2 `:path` query parsing now mirrors HTTP/1.1 (in-place percent-decoding); `Router` no longer asserts on a path sharing a prefix with a registered one but diverging at an unmatched segment; a malformed CRLF ending a chunked body returns `400` instead of waiting.
- OpenSSL error queue is cleared after `SSL_shutdown()` (stale errors misclassified on connection reuse); `ENOBUFS` on zerocopy responses falls back to copying; zerocopy data corruption under sustained load on virtual network devices fixed by draining completion notifications before each send (and `ENOBUFS` handling on TLS + kTLS).
- `CompressionConfig::maxCompressRatio` is strictly respected; a race in multi-threaded `stop()` and sweeping of tunnel connections were fixed.

### 1.2.0 Improvements

- `StaticFileHandler`: small files (128 KiB threshold by default) are read into memory instead of zero-copy transfer, plus faster directory listing, metadata and `sendfile` chunking.
- Compression: streaming compression starts with a small chunk size growing exponentially, brotli encoder state and zstd contexts are reused, and `HttpResponseWriter` no longer over-allocates for brotli and zstd.
- Connections are stored in a vector indexed by fd; no `memmove` for non-prepared HTTP/2 bodies; fewer `steady_clock::now()` calls; `std::memchr` CRLF search; binary search for HPACK static names; `HttpServerConfig::zerocopyMinBytes` (128 KiB); compression telemetry counters (`aeronet.http_responses.compression.*`); `WebSocketDeflate` validation; HTTP/2 hardening and metrics.
- **zlib-ng** (native mode, SIMD) replaces zlib for gzip / deflate and WebSocket `permessage-deflate` (`AERONET_ENABLE_ZLIBNG=OFF` keeps classic zlib, bumped to 1.3.2).
- New `fullVersionWithRuntime()`, clang-format 21, HTTP/2 benchmarks with `h2load` in CI.

## [1.1.0] - 2026-02-16

### 1.1.0 Breaking changes

- `HttpServerConfig::globalHeaders` must be key-value pairs separated by `http::HeaderSep`; invalid header names or values inserted in a response, or malformed concatenated headers in `HttpResponse` constructors, throw `std::invalid_argument`.
- Setting `Content-Type` and `Content-Length` through `header` / `headerAddLine` is prohibited (it was undefined behavior): use `contentType()` / `contentLength()` for streaming handlers, and set the content type with the body otherwise.
- `HttpRequestView::queryParams()` is now a map-like view collapsing duplicate keys (last value wins); `queryParamsRange()` keeps the duplicate-preserving iteration. `telemetryContext()` was removed from `HttpServer` / `SingleHttpServer` and telemetry metric methods (`DogStatsD` included) are no longer `const`.

### 1.1.0 New features

- **Direct compression**: inline bodies created through `HttpRequestView::makeResponse()` can be compressed at `body()` / `bodyAppend()` time (`DirectCompressionMode` `Auto` / `Off` / `On`, `CompressionConfig::defaultDirectCompressionMode`). See [Direct Compression](guides/compression.md#direct-compression).
- `HttpRequestView::makeResponse()` factories, `HttpRequestView::deferWork()` (run a task on a dedicated thread and come back to the event loop), `size` / `length` / `reserve` helpers on `HttpResponse`, and `HttpServerConfig::addTrailerHeader` (HTTP/1.1).
- New `HttpRequestView` helpers: `hasHeader`, `hasTrailer`, `hasPathParam`, `hasQueryParam`, `pathParamValue*`, `queryParamValue*`, `queryParamInt`, `headerRemoveLine`, `headerRemoveValue`. Router paths accept an asterisk as a non-terminal segment (`/files/*/metadata`).
- **`MSG_ZEROCOPY` support** (plain text and kTLS, Linux) through `HttpServerConfig::withZerocopyMode()` (`Disabled`, `Opportunistic` default, `Enabled`).
- New `AERONET_ENABLE_ASYNC_HANDLERS` option and an experimental C++20 module interface file.

### 1.1.0 Bug fixes

- `Content-Length` updated correctly by `bodyAppend()` on a captured body; **HEAD** responses with trailers omit the body and no longer switch to chunked encoding (RFC 7230 §4.3.2).
- `Accept-Encoding` parsing is closer to RFC 7231 §5.3.4 (highest `q` among duplicate encodings), and `h2c` connections handle the HTTP/1.1 `Upgrade` mechanism.

### 1.1.0 Improvements

- **Router radix tree** (about 40% faster pattern matching, lower memory), faster case-insensitive header hashing (FNV-1a), codec contexts reused, in-place compression of captured payloads, faster `HttpResponse::file()`, exponential `bodyAppend` growth, and a single shared compression buffer per server instead of per connection.
- Header values stored in `HttpResponse` / `HttpResponseWriter` are trimmed; `DogStatsD` reconnects automatically; `WebSocketConfig::maxMessageSize` is strictly enforced on decompression; prepared responses avoid body and trailer allocation for **HEAD**.
- `body(std::string&&, ...)` and `body(std::vector<std::byte>&&, ...)` only capture rvalues (an lvalue `std::string` selects the inline `std::string_view` overload, avoiding silent copies); an invalid chunked length returns `400` instead of `413`; `CompressionConfig::maxCompressRatio` default raised from `0.5` to `0.6`.
- ARM64 in CI, [Crow](https://github.com/CrowCpp/Crow) in the benchmarks, a `body-codec` scenario, and benchmark configurations split by connection count (default 50 per thread).

## [1.0.0] - 2026-01-17

First production-ready release of a modern, high-performance HTTP/WebSocket server library for Linux (C++23, GCC 13+ / Clang 21+, OpenSSL 3+ optional).

### Features

- **HTTP/1.1**: strict RFC 7230 parsing, keep-alive and pipelining, chunked bodies with trailers, size limits, streaming responses with backpressure, `HEAD`, `CONNECT`, `Expect: 100-continue`, configurable `TRACE`, duplicate header merging.
- **HTTP/2 (RFC 9113)**: HPACK, multiplexing with stream and connection flow control, ALPN `h2`, h2c prior knowledge and `Upgrade`, the same `HttpRequestView` API as HTTP/1.1, optional `PRIORITY`, CORS and middleware. (Server push is intentionally not implemented.)
- **Compression**: gzip, deflate, zstd and brotli (feature-gated), `Accept-Encoding` negotiation with q-values, inbound body decompression with safe limits (`413` / `415`), automatic `Vary`.
- **TLS**: file or in-memory PEM, SNI multi-certificate routing, optional or required mTLS, strict ALPN, TLS 1.2+, handshake timeout, session tickets with key rotation, kernel TLS with `sendfile`, hot reload of certificates and trust store, handshake and cipher metrics.
- **Static files (RFC 7232 / 7233)**: zero-copy `sendfile`, single-range requests, conditional requests, strong ETags, directory listing, path traversal protection.
- **WebSocket (RFC 6455)** with per-message compression, **streaming responses** (`HttpResponseWriter`), and **routing**: exact, parameterized (`/users/{id}`) and wildcard paths, global and per-path middleware, trailing slash policies.
- **Architecture and operations**: single-thread epoll event loop per server scaled with `SO_REUSEPORT` (`HttpServer` wrapper), Kubernetes probes (`/livez`, `/readyz`, `/startupz`), OpenTelemetry, DogStatsD, a JSON stats endpoint, per-server telemetry state and graceful drain.

### Security

- Overflow-checked buffers (`std::overflow_error`), `SafeCast` and compile-time checks against integer wraparound, configurable header and body limits (`431` / `413`), chunk size validation, `maxOutboundBufferBytes`, and multipart part, header and size limits.
- Static file path traversal protection (canonical paths, `..` segments rejected, `symlink_status()` checks, root confinement).
- Forbidden trailer headers rejected, `400` on malformed input, opt-in Slowloris header timeout, decompression expansion guards, `415` on unknown content codings, HTTP/2 frame and flow-control validation.
- ASAN / UBSAN and clang-tidy in CI, about 94% code coverage, no global mutable state.

### Known limitations (planned for later releases)

HTTP/2 `CONNECT` (use HTTP/1.1), multi-range responses, pluggable logging sinks, deterministic network fault tests and OCSP stapling.

### Compatibility

No breaking changes from 0.8.x. Build instructions are in [docs/getting-started/install.md](getting-started/install.md), the live benchmark dashboard at <https://sjanel.github.io/aeronet/benchmarks/>, security reports go to <dev.sjanel@gmail.com> (not public issues), and the roadmap in [docs/ROADMAP.md](ROADMAP.md).
