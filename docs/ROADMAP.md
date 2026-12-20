# aeronet Roadmap - Planned / Not Implemented

Sorted by category, then by priority.

- [Features](#features)
- [Performance](#performance)
- [Security and robustness](#security-and-robustness)
- [Technical debt](#technical-debt)
- [Tests and CI](#tests-and-ci)
- [Upstream dependencies](#upstream-dependencies)
- [Design notes](#design-notes)

## Features

### High priority

- **Coroutine client API** (`co_await client.get(...)`) on a running server event loop, so that handlers call upstreams without blocking. It also unlocks HTTP/2 multiplexing in the client (one stream at a time per connection today), parallel page subresources and the reverse proxy.
- **Inbound request body streaming** to handlers, to process uploads in bounded memory (a [documented limitation](guides/requests.md#limits-and-timeouts)).
- **Streaming multipart parsing**, part by part (also a [documented limitation](guides/requests.md#forms-and-file-uploads)).

### Medium priority

#### Server

- **Server-Sent Events**: an `SseWriter` over `HttpResponseWriter` (`text/event-stream` framing with `id`, `event`, `data`, `retry`). No compile flag.
- **Authentication middleware** (Basic / Bearer) wiring the [JWT verifier](modules/jwt.md) to a pluggable validator, and a client-side JWKS fetch + cache helper.
- **Cookies and sessions** (`AERONET_ENABLE_SESSIONS`): a `Set-Cookie` builder with all attributes, and an in-memory session store (TTL, pluggable backend, HMAC-signed cookie).
- **Request ID**: adopt or generate `X-Request-Id`, set it on the response and on the OpenTelemetry spans.
- **Tracing**, in order ([Spans](operations/observability.md#spans)):
  1. middleware spans as children of their request span (each is a sampled root span of its own today);
  2. incoming trace context (`traceparent`, `tracestate`), with parent-based sampling.
- **Pluggable logging sink API** for non-access logs (only the spdlog backend has custom sinks today).
- **Parser diagnostics**: byte offset in parse errors.
- **Protocol Buffers**, after the [delivered](modules/protobuf.md) bodies and `Accept` negotiation:
  - ProtoJSON options and deterministic serialization, in an aeronet `ProtobufConfig` (their names differ between protobuf versions);
  - length-delimited message streams over `HttpResponseWriter` and `readBody()`;
  - Connect unary, then gRPC unary over HTTP/2.

#### HTTP and WebSocket clients

- **`TE: trailers`**: a client config flag to send it (`TE` is reserved today), with `Connection: TE` in HTTP/1.1, and the trailers of the responses kept apart from their headers (`trailers()` of the `HttpResponse`), discarded today.
- **Cancel an exchange from another thread** (today only a `ResponseBodySink` or `inactivityTimeout` stop one).
- **Client telemetry**: pool hits and misses, retries, cache hits, redirects, decompression, through `TelemetryContext`.
- **Cookie jar** ([today](modules/http-client.md#cookies) in memory only): Netscape `cookies.txt` import and export; the public suffix list (optional libpsl) behind `RegistrableDomain()`, and same-site checks on registrable domains.
- **Happy Eyeballs** (RFC 8305) for `HttpClient` and `WebSocketClient`: a black-holed first address fails after `connectTimeout` today.

### Low priority

#### Server

- **Reverse proxy** on top of the client: `X-Forwarded-*` / `Via` rewriting, round-robin and least-connections balancing.
- **Response caching middleware** (`AERONET_ENABLE_RESPONSE_CACHE`): in-memory LRU keyed by method, path and `Vary`, honoring `Cache-Control` and `If-None-Match`, with a memory budget.
- **ETag for dynamic responses** (`304 Not Modified`), as static files have.
- **`Accept` content negotiation**: q-values, `406 Not Acceptable`.
- **IP access control**: per-route CIDR allow and deny lists, `403`.
- **Per-route metrics**: request counts and latency.
- **Config reload on `SIGHUP`**, applying the mutable fields through `postConfigUpdate()`.
- **WebSocket pub/sub**: topics that connections subscribe to, with broadcast.
- **Per-SNI mTLS policies**.
- **Encoded slash option**: `%2F` in a path is always a `400`, but some APIs put one in identifiers. A `Keep` parsing mode in `HttpServerConfig` (the path is decoded before routing) would leave it encoded in `req.path()`, and must then keep `%25` encoded too.

#### WebSocket client

- Per-connection reconnection policies.
- WebSocket over HTTP/2 (RFC 8441).
- Delivery of large messages in pieces.

#### HTML and JavaScript pages ([#738](https://github.com/sjanel/aeronet/issues/738))

- **Next.js sites**, in order of impact:
  1. `ReadableStream`: the app router hydrates from one (seen on nextjs.org), without it the page stays as rendered by the server. Its prefetches have their own header, `Next-Router-Prefetch`;
  2. locale data in `Intl` (a CLDR subset, optional): the en-US formats cause hydration mismatches;
  3. `document.scripts`, `forms`, `images`, `links`, `createTreeWalker()`, `window.getSelection()`, the content operations of `Range`;
  4. `childNodes` returning the same list while the node does not change: DOMPurify removes the forms without it.
- **Web APIs**:
  - `MutationObserver` records (it never calls back), `WebPage::waitForSelector()`;
  - default actions of clicks and form input (links, checkboxes, submission), which need `POST` navigations;
  - import maps, JSON modules, `crossorigin` credentials of `import()`;
  - `redirect: 'manual'` and `'error'`, a preflight cache;
  - `Blob`, `FormData`, the other streams (`Response.body`).
- **JavaScript in the Conan package**: contribute a QuickJS-ng recipe to Conan Center, or support Bellard's QuickJS.
- **Initial GC threshold**: a larger one saves 30 µs on the first use of the network APIs, but lets garbage grow near `maxScriptMemory`.
- **CDP driver** (optional): drive Chrome or Lightpanda over the [WebSocket client](protocols/websocket-client.md).

#### Long-term

- **HTTP/3 / QUIC**: not recommended in the near term. It replaces the transport (UDP, own loss recovery, QPACK), so it means wrapping an existing stack, a heavy dependency. If it becomes strategic, start with a time-boxed spike giving a go / no-go: dependency (`ngtcp2` + `nghttp3`, `quiche`, `lsquic`), integration of UDP and timers in the event loop, and reuse of the handler API.

## Performance

None of these gains is proven: measure before changing code.

### Medium priority

- **Cold file reads** block the whole event loop for 80 µs to 0.8 ms per page-cache miss: [design notes](#asynchronous-reads-of-cold-files).
- **HTTP/2 stream lookup and layout**: benchmark lookup, DATA / WINDOW_UPDATE and close churn from 1 to 10k streams, then choose between the flat hash map, a recent-stream cache, denser indexing and a hot / cold split.
- **TCP cork policy**: count packets and syscalls with and without `TcpCorkGuard`. Without `TCP_NODELAY` nothing is corked, so files above `inlineFileThresholdBytes` can wait 40 ms for an ACK. Corking them removed the waits up to 140 KB, but gave 64 KiB files a p99 of 36 ms (1.1 ms without): understand that first.

### Low priority

#### CPU and memory

- **Header lookup and mutation**: `HttpMessage` rescans its flat buffer. Profile 4 to 32 headers before considering an index (no allocation, no growth of the common case).
- **`Content-Length` getting shorter** moves the body (`bodyInlineSet()`, `bodyInlineAppend()`, direct compression). Measure how often, then consider leading zeroes or trailing spaces.
- **JWT / JWKS**: linear `Jwks::find()` and branchy base64url decoding. Benchmark by algorithm, token size and key count, including failure paths.
- **Hot object layout**: `sizeof` and cache-line profile of `ConnectionState`, `Http2Stream`, `WebSocketHandler`, `HttpMessage`, `HttpRequestView` and client connection state at 10k objects.
- **zlib streaming** (not zlib-ng): each streamed response recreates the deflate state (4 allocations of 64 to 128 KiB).
- **Missing benchmark**: fragmented and compressed WebSocket messages, end to end.
- **Tracing**: measure the HTTP/2 and middleware spans in [tracing-span_bench.cpp](../benchmarks/internal/tracing-span_bench.cpp). Baseline of the HTTP/1.1 request span: about 90 ns and no allocation on the event loop, against 1.65 µs and 35 allocations through the opentelemetry-cpp SDK.

#### Network and platform

- **Linux `io_uring` backend**: small measured ceiling, measure on CI hardware first ([design notes](#linux-io_uring-backend-design-study)).
- **epoll quick wins**: no `epoll_ctl(DEL)` before `close()` (+0.6 to +1.1% on connection churn), and one read per timer tick in `TimerFd::drain()`.
- **kTLS for file responses only**: kTLS is [off by default](protocols/tls.md#kernel-tls-ktls) (slower for in-memory bodies, much faster for files), but OpenSSL decides it at the handshake and does not expose what enabling it later needs.
- **Client reads**: fixed 16 KiB chunks today. Benchmark 4 / 16 / 64 KiB and adaptive growth before adding a setting.
- **Client reconnection latency**: a bounded DNS cache and TLS session reuse, once resolver, TCP and handshake times are measured apart.
- **PGO / BOLT**: evaluate against Release + IPO, as an opt-in build recipe.
- **Windows IOCP backend** instead of WSAPoll: a shift from readiness to completion.
- **macOS `EVFILT_TIMER`**: `TimerFd::armPeriodic()` is a no-op there (poll timeouts instead).

## Security and robustness

### Medium priority

- **Fuzzing, further oracles**: HTTP/1.1 vs HTTP/2 parity, nghttp2 as a second HPACK oracle, SIMD vs scalar kernels, OSS-Fuzz.
- **Proxy-based fault injection** (Toxiproxy or a small harness): latency, connection cuts, truncation and partial writes on full binaries, without privileges. Nightly, non-blocking for PRs.
- **Web pages**: a list of allowed origins, fuzzing of the bindings, an out-of-process sandbox (seccomp, landlock).

### Low priority

- **`tc netem` between network namespaces** (`tests/e2e/`): retransmits, delayed ACKs, zero windows. Privileged, so nightly only, keeping pcap and logs to reproduce failures.

Known limit of the existing `FaultInjectingTransport` tests: a simulated read `EAGAIN` hangs an integration test (no new edge with `EPOLLET`), so it is tested at unit level only.

## Technical debt

Goals: reduce duplicated code, split oversized multi-responsibility functions, and simplify tangled control flow without regressing hot-path performance. Keep zero-copy / single-allocation `RawChars` appends, SIMD kernels, tight wire parsers and flat switch tables intact; prefer outlining cold paths (`AERONET_NOINLINE`), compile-time templates / CRTP, and `inline` / `static` helpers. Respect module boundaries and compile-time feature flags.

### High priority

| Module | Target | Debt and performance-safe fix |
| --- | --- | --- |
| Cross-module (`html` / `tech`) | `html-encoding.cpp`, `utf8-scalar.hpp` | `AsciiPrefixSize` / `IsValidUtf8` duplicates `IsValidUtf8Scalar` and drives lexbor with a 4 KiB stack buffer: add `IsValidUtf8Scalar(std::string_view)` in `tech` and call it directly (perf-positive). |
| Cross-module (`http2` / `objects`) | `http2-header-is-valid.hpp`, `http-header-is-valid.hpp` | `IsValidHTTP2HeaderName` duplicates `http::IsValidLowerCaseHeaderName` and a 256-byte lookup table: check leading `':'` and delegate to `objects`. |
| Cross-module (`client` / `tls`) | `http-client-tls-context.cpp`, `tls-context.cpp` | `ToOpenSslTlsVersion` and min/max protocol-bound setup duplicated verbatim: export `ConfigureTlsProtocolBounds(ssl_ctx_st*, ...)` from `aeronet_tls`. |
| Cross-module (`websocket` / `objects`) | `upgrade-handler.cpp`, `uri-host.cpp` | `IsSameOriginRequest` duplicates `http::IsSameHostAndPort` default-port stripping and CI comparison: reuse `objects`. |
| `server` | `static-file-handler.cpp` (`StaticFileHandler::operator()`) | 227 LOC mixing method check, directory index, LRU cache, `304`/`412`, `Range`/multipart (depth 5), and inline/`sendfile`: outline `serveDirectory()`, `tryServeRangeRequest()`, `applyConditionalHeaders()` (`AERONET_NOINLINE`). |
| `server` | `http2-protocol-handler.cpp` (`onHeadersDecoded()`) | 230 LOC mixing admission, RFC 9113 checks, `:path`/`:authority`, `Content-Length`, redirect/encoding, `100-continue`: keep `endStream` fast path flat; extract `validateRequestTargetAndHost()` and `AERONET_NOINLINE prepareForRequestBody()`. |
| `server` | `http1-pipeline.cpp` (`serveRequests()`, `handleExpectHeader()`) | 224 LOC (cog 100) and depth 6: outline cold leading-empty-line trimming and incomplete-body/`100-continue` paths (`AERONET_NOINLINE`, shrinks hot-loop icache); extract `emitInterimResponse()` and `handleCustomExpectationToken()`. |
| `server` | `connection-io.cpp` (`ConnectionIo::flushOutbound()`) | 7-clause `&&` with embedded `disableWritableInterest()` side effect followed by a redundant re-check of the drained predicate: compute `outputDrained` once and flatten writable-interest toggling (removes redundant hot-path checks). |
| `http` | `http-message.cpp` (`finalizeForHttp1()`, `setBodyHeaders()`) | ~249 LOC (cog 135) and 9 flags interleaved with 9 `#if` compression guards: outline cold HEAD/chunked+trailers paths (`AERONET_NOINLINE`, perf-positive for common HTTP/1.1 fast path) and compute a stack `DirectCompressionPlan` under one `#if`. |
| `http` | `http-codec.cpp` (`HttpCodec::TryCompressBody()`) | ~205 LOC mixing header shifts, RAII restore, one-shot/streaming compression, and backward compaction: split into TU-local `static` `CompressStreamingInPlace` and `RewriteCompressedHead` on the same `RawChars`. |
| `http` | `path-handler-entry.cpp` | ~65 LOC duplicated across `assignNormal/Async/StreamingHandler` and ~95 LOC across copy/move ctors and assignments: unify behind private member templates for handler registration and 3-way slot dispatch. |
| `http` | `router.cpp` (`ExtractConstraintPattern`, `ParsePattern`, `insertChild`, `insertRoute`) | 3 diverging `{param:constraint}` brace scanners (~75 LOC, drift on `:` and `}}`) and 153-LOC `insertRoute()` (cog 94): share `FindClosingParamBrace()` and split cold `insertRoute()` into `splitRadixEdge()`, `tryReuseOrValidateWildcard()`, `attachRoute()`. |
| `client` | `http2-connection.cpp` (`exchangeForHttp2()`), `http1-response-parser.cpp` (`installBody()`) | 248 LOC (cyc 59) + ~30 LOC duplicated buffered decompression/body install: split `exchangeForHttp2()` into `sendRequestBody()`, `sendRequestTrailers()`, `finalizeStream()` and share `FinalizeBufferedBody()` (removes cross-protocol `friend` coupling). |
| `client` | `cookie-jar.cpp` (`CookieJar::store()`) | 145 LOC (cyc 51, already triggering GCC register spills): extract `ResolveDomainAttribute()`, `ValidateCookieSecurity()`, `replaceOrDeleteExisting()`. |
| `client` | `websocket-client.cpp` (`poll()`, sync vs async handshake) | 142 LOC (depth 5) + ~35 LOC duplicated handshake setup/finalization/cancel: extract `dispatchEvent()`, `serviceConnection()`, handshake helpers, and merge `_writeBlocked` / `_writeWantsRead` into a 3-state `uint8_t` enum. |
| `http2` | `hpack.cpp` (`HpackDecoder::decode()`) | 175 LOC (cyc 30): keep indexed/literal hot loop flat; outline cold dynamic-table size update, skipped-field storage reclaim, and oversized-block finalization (`AERONET_NOINLINE`, improves hot-loop icache). |
| `http2` | `http2-connection.cpp` (`handleSettingsFrame()`, `handleHeadersFrame()`) | 107 LOC and 88 LOC: extract cold control/admission helpers (`handleSettingsAck()`, `applyPeerSettingsEntries()`, `applyPeerInitialWindowSize()`, `admitPeerStream()`). |
| `websocket` | `websocket-deflate.cpp` (`ParseDeflateOffer()`, `ParseDeflateResponse()`) | ~50 LOC duplicated with `;`-splitting drift: unify over `http::HeaderParametersIterator` via a file-local `template <bool IsOffer>`. |
| `websocket` | `websocket-frame.cpp` (`ParseFrame()`), `websocket-handler.cpp` (`handleDataFrame()`) | 179 LOC and 89 LOC: outline cold RSV1/extended-length parsing and fragmented/compressed reassembly (`AERONET_NOINLINE handleBufferedDataFrame()`) out of the hot 7-bit / unfragmented fast paths. |
| `websocket` | `websocket-compress.cpp` (`WebSocketDecompressor::decompress()`) | 79 LOC with `trailerSet` mid-loop input swap and 8 exits: split into two explicit phases (payload inflate, then 4-byte trailer inflate). |
| `web` | `js-network.cpp` (`MakeRequest()`, `Fetch()`, `OnRedirect()`) | 135 LOC (cyc 35) and overloaded `request.preflight` loop control: extract `ValidateRequestPolicy()`, `PopulateRequestHeaders()`, `ValidateFinalResponse()`, and use `enum class RedirectStatus : uint8_t` on `RedirectChain`. |
| `web` | `js-module.cpp` (`FetchAndCompile()`, `RunInlineModule()`, `NormalizeModuleName()`) | 92 LOC + ~45 LOC duplicated QuickJS broken-map/root-error protocol: extract `FetchModuleCode()`, shared `CompileAndTrackModule()`, `FailAtRootOrStub()`, and flat `ResolveModuleTarget()`. |
| `web` | `page.cpp` (`Page::run()`), `js-window.cpp` (`Storage` / exotic atoms) | 84-LOC `Page::run()` -> extract `finishTask()`, `runScripts()`, `drainTimers()`; ~50 LOC `Storage`/atom boilerplate -> compile-time `StorageMethod<Fn>`/`StorageGetter<Fn>` wrappers and stack `AtomKey` helper. |
| `objects` | `http-payload.cpp`, `request-task.hpp` | ~138 LOC duplicated in `HttpPayload` (`append` overloads, 3-way immutable-buffer promotion, `ensureAvailableCapacity[Exponential]`) and ~70 LOC between `RequestTask<T>` and `RequestTask<void>` (with drift): forward `append(const HttpPayload&)`, add `AsImmutableView`, unify capacity with `template <bool Exponential>`, and share `RequestTask` via `detail::RequestTaskPromise<T>`. |
| `objects` | `http-server-config.cpp` (`validate()`), `accept-encoding-negotiation.cpp` (`negotiate()`) | Split 116-LOC `HttpServerConfig::validate()` into TU-local helpers matching `ValidateTls`; in `EncodingSelector::negotiate()`, drop redundant `identityExplicit` flag/CI-compare in favor of `listedEncodings` bit check (perf-positive) and split parsing from ranking. |
| `tech` | `url-decode.cpp` (`DecodeInPlaceImpl`, `DecodeQueryParamsInPlace`) | Nesting depth 5 + duplicated key/value `memmove` shifts (O(N^2) on escaped queries): flatten `DecodeInPlaceImpl` with a separate `out` cursor and stream keys/values in a single pass (perf-positive). |
| `tech` | `glaze-chrono-durations-adapters.hpp` | ~75 LOC across 8 `milliseconds`/`seconds` x `JSON`/`YAML` specializations (plus dead `start` save): collapse with `ChronoDuration` concept and `template <uint32_t Format, ChronoDuration D>`. |
| `sys` | `socket-ops.cpp`, `event-fd.cpp`, `timer-fd.cpp` | ~34 LOC duplicated in `IsConnectionStale`/`IsPeerClosed` -> share `ProbeSocket(fd, staleOnReadableData)`; ~45 LOC duplicated non-Linux wakeup pipe/socket-pair -> compose `EventFd` in `TimerFd` or share wakeup-pair helpers. |
| `sys` | `transport.hpp` (`OperationsFor`), `transport.cpp` (`socketWrite(span)`), `base-fd.cpp` (`close()`) | Extract static backend thunks from 91-LOC `OperationsFor`; isolate 5 `#ifdef` blocks in 102-LOC `socketWrite(span)` into inline `IoVec` helpers; move `while (true)` into POSIX branch of `BaseFd::close()` with early return and Windows `switch (_kind)`. |
| `tls` | `tls-context.cpp` (`TlsContext::TlsContext()`) | 152 LOC (cog 54) + ~35 LOC duplicated between default and SNI `SSL_CTX`: extract `configureSslCtx()`, `attachOcspStaple()`, `attachKeyLogWriter()`, `initAlpn()`, `initTicketStore()`, `initSniRoutes()`. |
| `jwt` | `jwt.cpp` (`Jwt::tryDecodeImpl()`) | 160 LOC (cyc 53, 23 returns): factor into TU-local `inline` helpers (`SplitCompactJws`, `ParseAndCheckHeader`, `ExtractClaims`, `ValidateRegisteredClaims`). |
| `test_support` | `test_tls_http2_client.cpp`, `test_tls_client.cpp`, `test_util.cpp`, `test_echo_server.cpp` | ~210 LOC duplicated across 3 HTTP/2 frame-pumping loops + 9 `select`/`poll` blocks; `readAll` (151 LOC, depth 8) vs `recvWithTimeout` (128 LOC, depth 6) framing duplication with active final-header `Content-Length` bug in `test_tls_client.cpp`; ~83 LOC duplicated in `simpleGet`/`parseResponse`/`dechunk`; 174-LOC `StartEchoServer`. Extract `PollSocket()`, `pumpFramesUntil()`, `IsHttp1ResponseComplete()`, reuse `dechunk`, and split `StartEchoServer`. |

### Medium priority

| Module | Target | Debt and performance-safe fix |
| --- | --- | --- |
| Cross-module (`http2` / `websocket` / `objects` -> `tech`) | `http2-read-write.hpp`, `websocket-utf8.cpp`, `websocket-frame.cpp`, `otlp-wire.hpp` | Add header-only `tech/endian.hpp` (`ReadBE`/`WriteBE`/`ReadLE`/`WriteLE`) and replace manual byte-shift loops in `websocket-frame.cpp` and `sha1.hpp`. |
| Cross-module (`client` / `http` / `objects`) | `response-streamer.cpp`, `http-codec.cpp`, `encoding.hpp`, `decompression-config.hpp` | ~50 LOC of `#ifdef` content-coding ladders and expansion-ratio clamping: add `ParseSupportedContentCoding()` in `encoding.hpp` and `DecompressionConfig::computePlainBytesLimit()` in `decompression-config.hpp`. |
| Cross-module (`websocket` / `http` / `objects`) | `websocket-client-handshake.cpp`, `upgrade-handler.cpp`, `http-message.cpp`, `http-codec.cpp` | Add `HeaderValueListFindCI()` and `HeaderValueListContainsCIOrWildcard()` in `objects/http-header-value-reverse-tokens-iterator.hpp` to replace 4 local token-search loops. |
| Cross-module (`client` / `objects` / `tls` / `websocket`) | `http-client-config.hpp`, `http-server-config.hpp`, `tls-config.hpp`, `websocket-endpoint.hpp` | ~50 LOC of range-assignment boilerplate: add `DynamicConcatenatedStrings::assign(R&&)` in `tech` and `AssignHttp1Headers(ConcatenatedHeaders&, R&&)` in `objects`. |
| Cross-module (`web` / `html`) | `html-tree-walk.hpp`, `page.cpp`, `script-queue.cpp`, `form-controls.cpp`, `js-dom.cpp`, `page-selector.cpp` | Add inline `WalkSubtrees`, `RootNodeOf`, `FirstElementNodeFrom<kNext>`, and `CharacterDataView` in `html/src/html-tree-walk.hpp` (replaces 5 subtree walks, 3 root walks, and direct Lexbor `lxb_dom_character_data_t` casts in `web`). |
| `server` | `http1-pipeline.cpp` / `http2-protocol-handler.cpp`, `multi-http-server.cpp`, `rate-limit.cpp`, `http2-writer-transport.hpp` | Factor shared non-virtual streaming-handler invocation helper (~40 LOC dup); deduplicate 4 stats merge loops, 2 shard eviction passes, and duplicate empty-DATA `END_STREAM` branches. |
| `server` | `multipart-form-data.cpp`, `static-file-handler.cpp`, `async-handlers.cpp`, `http2-protocol-handler.cpp`, `server-updates.cpp` | Split `MultipartFormData::parse()` (116 LOC) and `CollectDirectoryListing()` (107 LOC); flatten `processAsyncCallbacks()` (depth 6) and `flushPendingSends()`; add a stack RAII rollback guard in `applyPendingConfigUpdates()`. |
| `http` | `router.cpp`, `route-constraint.cpp` | Split cold `insertChild()` (138 LOC); share `AERONET_ALWAYS_INLINE` trailing-slash resolver; apply CFG-preserving guard inversions in `matchImpl()` (depth 7 -> 3); collapse 20-LOC duplicated greedy loop + 2 `goto`s in `FastPattern::matches()`. |
| `client` | `http-client.cpp`, `websocket-client.cpp`, `http11-connection.cpp`, `upgrade-handshake.cpp`, `http2-connection.cpp` | Extract `executeAttempt()` and cold `applyRedirect()`; group trivially-movable fields into a sub-struct to eliminate hand-maintained ~20-member move ops; invert `bytesProcessed > 0` in `exchangeForHttp11()` and share `MakeDecodeContext()`/`MapParserError()`/`StepProxyTunnelRead()`; early-return trailers in `Http2ClientEngine::onHeadersDecoded()`. |
| `http2` | `http2-stream.cpp`, `hpack.cpp`, `http2-connection.cpp` | Deduplicate `onSend/RecvHeaders/Data` (~65 LOC) and send/recv window helpers (fixes missing `increment != 0` assert on recv); extract `storePseudoHeader()` from `HpackDecoder::storeHeader()` (90 LOC); outline discarded-frame credit replenishment in `handleDataFrame()` (86 LOC, 4x manual calls). |
| `websocket` | `websocket-endpoint.hpp`, `websocket-deflate.cpp`, `websocket-handler.cpp` | Forward 3 `WebSocketEndpoint` builders to `WithFullConfig` (collapses 4 closure types to 1); share `AppendDeflateParams()`; simplify `handleControlFrame()` close state machine (`CloseReceived` transient hack) and delete dead write-only `_closeCode` (saves 2 bytes/handler). |
| `web` | `js-dom.cpp`, `js-window.cpp`, `js-form.cpp`, `js-prelude.cpp`, `form-controls.cpp` | Factor HTML memory-budget checks, reflected-attribute setters, `Page::lazyMember()`, `InstallWindow()` sub-installers, and `CheckDocumentElementInsertion()`; in `js-prelude.cpp`, deduplicate `setPair`/`define`/`XHR.#finish`, replace `XHR.send` sentinel `{}` objects with `#generation` counter (saves 1-2 JS allocations/send), and split `Intl` `formatToParts`; branch `FormControls::attributeAdded()` cleanly by tag. |
| `objects` | `dogstatsd.*`, `tracing/tracer.hpp`, `otel-tracer.cpp`, `void-tracer.cpp`, `compression-config.cpp`, `telemetry-config.cpp` | Default `MetricLabels labels = {}` across metric overloads (~95 LOC); extract OTel `recordInstrument` template and `TelemetryContext` ctor helpers; merge 3 `preferredFormats` passes (including O(N^2) dup check) into one `uint8_t seenMask` pass in `CompressionConfig::validate()`; decouple hidden env/tag mutations in `TelemetryConfig::validate()`. |
| `tech` / `sys` | `duration-string.cpp`, `socket-ops.cpp`, `tcp-connector.*`, `socket.cpp`, `unix-socket.cpp`, `connection.cpp`, `sendfile.cpp` | Factor `duration-string.cpp` unit parsing/throws and remove duplicate `"d"` entry in `kDurationUnits`; centralize non-blocking/cloexec/no-SIGPIPE socket setup across 5 sites; replace `ConnectResult`'s 3 overlapping bools with a 4-state `enum class Status : uint8_t`; add RAII `EventHandleGuard` to Windows `Sendfile()` (4 manual `CloseHandle` exits). |
| `tls` / `jwt` | `tls-transport.cpp`, `tls-config.cpp`, `jwt-key.cpp` | Extract `TlsTransport::classifyOpenSslError()` (repeated 3x, ~45 LOC); split 121-LOC `TLSConfig::validate()` and scan `alpnProtocols` once; extract `BuildPublicKeyFromParams()` in `jwt-key.cpp` (`RsaPublicFromNE` / `EcPublicFromXY`). |
| `test_support` | `sys-test-support.hpp`, `fault-injecting-transport.cpp`, `test-transport.cpp`, `test_tls_client.cpp` | Deduplicate `accept`/`accept4`, action-pop stubs, and `ResolveReal*` wrappers; share `FaultPolicyTracker` across both test transports; split `TlsClient::writeAll()` and `TlsClient::init()`. |

### Low priority

- **Cross-module**: share `http::ConnectionOptions` + `ScanConnectionTokens` in `objects` (`http1-response-parser.cpp` / `http-request-view.cpp`); add a precomputed-digits `WriteContentTypeContentLengthDoubleCRLF` overload and `WriteConcatenatedHeadersTail` (`http-request.cpp` / `http-response.cpp` / `http-message.cpp` / `header-write.hpp`); add `FindHeaderParameter()` in `objects/header-value-parameters.hpp` and `aeronet::isalpha()` in `tech/cctype.hpp`.
- **`server`**: factor `RequestPipeline::runMiddlewareChain<Phase>` in `http-request-dispatch.cpp`.
- **`http`**: share `ValidateRemovableHeader`, `ValidateTrailerLine`, `FindRemovableTokenSpan`, and `Trailer:` formatting helpers across `http-message.cpp` and `http-response-writer.cpp`.
- **`client`**: centralize the OpenSSL `#ifdef` guard in `HttpClient::ensureTlsReady()`; extract `ConfigureAlpn()` and `ConfigureTrustStore()` in `http-client-tls-context.cpp`; outline the idle-drain loop in `Http2ClientEngine::prepareForReuse()`.
- **`websocket` / `html`**: extract `#ifdef AERONET_ENABLE_ZLIB` from `WebSocketHandler::sendData()` into `trySendCompressed()`; extract `ParseOrThrow()` in `html-parent-node.cpp`.
- **`objects` / `jwt`**: expose `BufferCache::AllocCallback` / `FreeCallback` to remove 4 codec allocator trampolines; extract `IsFatalSocketPathError()` in `dogstatsd.cpp`; split `JwtKey::FromJwkDoc()` per `kty` with a `constexpr` EC curve table.
- **`tech` / `sys`**: forward `JoinStringView` to `JoinStringViewWithSep` (`static-string-view-helpers.hpp`); forward `CreateFileBaseFd(std::string_view)` to the `const char*` overload (`file.cpp`); extract `HostResolver::tryStartThreadLocked()` (`host-resolver.cpp`).

### Audited hot paths (leave untouched)

Inspected during the audit and intentionally excluded because restructuring risks regressions in latency, throughput, allocations, or I-cache:

- **`server`**: `SingleHttpServer::eventLoop`, `acceptNewConnections`, `handleReadableClient`; `Http1Pipeline::readHead`; `decodeChunkedBody` / `decodeTrailers`; `ConnectionIo::queueData`; `ConnectionState::transportFile`; `ProtocolDispatch::processSpecialProtocolHandler`; `ServerStats::json_str`; `TunnelManager::relayToStream` / `forward`.
- **`http` / `objects`**: `HttpRequestView::initTrySetHead`; `HttpMessage::bodyInlineSet` / `bodyInlineAppend`; `HttpResponseWriter::writeBody` / `end`; `DualBufferDecodeLoop`; `RouteConstraint::TryCompileFast`; `ParseChunkSizeLine`; `IsIPv4Address` / `IsIPv6Address`; `HeaderValueReverseTokensIterator::next`; `DogStatsD::appendMetric`; streaming codec `decompressChunk` and `BrotliScratch::Alloc`; declarative `*-glaze.hpp`.
- **`client`**: `Http1ResponseParser::parseResponse` / `parseChunkedBody` / `parseBody`; `WebSocketConnection::read`; `HttpClient::buildCacheKey`; `CookieJar::AppendCookies`; `HttpRequest::method` / `methodLen`.
- **`http2` / `websocket`**: HPACK Huffman encode/decode, `HpackEncoder` lookup/encode, `HpackDecoder::decode` core dispatch, `Http2Connection` gather-write output blocks; SIMD UTF-8 (`ValidateSsse3`/`Avx2`/`Neon`), SIMD masking (`MaskBytes`), unrolled `SHA1::transform`, `IsValidHTTP2HeaderValue` (RFC 9113 SWAR loop).
- **`web` / `html`**: `HtmlInterfaceOfTag` switch table; `LocaleCompare` ASCII fast path; C++ `SplitUrl` (avoids loading JS `kNetworkPrelude`); `ForEachOption`; Lexbor token/DOM-limit/subtree-walk/equality/JSON-scan/CSS-prepare hot paths.
- **`tech` / `sys` / `tls` / `jwt`**: `EventLoop::poll`; `format-lite`; `TryParseTimeRFC7231`; SIMD `CaseInsensitiveEqual` / `tolower` / `ascii-lower-mask`; `Copy` / `ndigits` / `CityHash32` / `ObjectPool::Slot`; `TlsTransport::read` / `write`; `Jwt` two-pass JSON append and `sign` / `verify`; `TlsContext` handshake callbacks (`SelectAlpn`, `SelectSniRoute`, `processTicketUnlocked`).

## Tests and CI

Goals: every test binary well under 10 s in Debug, each behaviour tested once at the cheapest layer plus one integration scenario, no loss of coverage or assertions.

### Medium priority

#### Slow tests

The slowest binaries, run alone in Debug, are `http2-core_test`, `http-connect_test`, `http-async_test`, `http-core_test` and `http-backpressure_test` (7 to 8 s each): mostly timeout tests (keep-alive, body read, ping) and connections in progress, which take real time. `http2-connect_test` went from 11 s to 3.4 s.

- **Dead waits**:
  - `recvWithTimeout` reaching its timeout: about 1 s in the whole suite, mostly negative checks of `http2-core_test` (`IdleConnectionClosesWithAGracefulGoAway`, `PingKeepAliveClosesTheConnectionOfADeadPeer`). The gtest logs list them: `timeout reached in recvWithTimeout`.
  - `HttpConnectDefaultConfig.ClientClosingDuringResolutionCancelsTheTunnel` and `ClientClosingWithItsRequestIsClosedRightAway` (sleeps around a 300 ms `getaddrinfo` delay), `Http2ConnectTest.InitialWindowSizeIncreaseResumesTheTunnel` (200 ms without credit).
- **Real time**, needing an injectable clock or sub-second intervals: `HttpTlsHandshakeCallback.RefillsRateLimitAfterInterval` (whole-second refill of the handshake rate limit), `HttpDate.*` and `ProtocolParity.DateIsTheSecondOfTheGenerationOfTheResponse` (wall-clock seconds, 0.4 to 2 s each).
- **SYN retransmission** (1 s): the tests whose connection to a `StalledListener` completes (`ConnectResponseWaitsForTheConnectionToTheTarget` over HTTP/1.1 and HTTP/2, `TargetReadableBeforeItsConnectionCompletesIsNotReadUntilThen`, `FailureToStopWatchingTheConnectedTargetClosesTheTunnel`).
- **Too much work**: `TlsContextTest.EveryAllocationFailureDuringConstructionThrowsCleanly` (4 s, a construction per allocation), `HttpParserAudit.ChunkedBodyDecodingDoesNotDependOnReads` (2.5 s of 1 to 3 ms pauses between parts), `WebSocketUtf8.*` (3.7 s of SIMD kernels at `-O0`: a smaller sample in Debug would cut the coverage of the Debug CI legs too), large payloads of `ProtocolParity` (0.7 s each) and `HttpClientCompressionE2E`, `HttpCodecCompression.TryCompressResponseStressWithDifferentScenarios` (pairwise combinations).
- **Leave alone** without deterministic hooks: `ZerocopyMode.*`, `HttpBackpressure.*`, `HttpKeepAlive.*`, `WebSocketTimeouts.*`, the tunnel backpressure tests of `Http2ConnectTest` (300 ms without credit or progress), the inactivity and ping timeout tests.
- **What worked before**: one certificate per process (`test::SharedEphemeralCertKey()`: an RSA key takes 50 to 200 ms to generate), waiting on `/proc/net/tcp` states instead of sleeping (`WaitForConnectionInProgress`, `WaitForPeerToLeaveEstablished`), `GetAddrInfoHold` instead of delays, the `use_count()` of a `shared_ptr` to tell that a component dropped it, a short `pollInterval` for the private servers stopped by a predicate, a half-close ending a check that nothing is answered, `TCP_NODELAY` on test clients (look for tests all at 40-45 ms), faster readers where the pace is not asserted.

#### Test infrastructure

- **Isolation**: tests sharing a server leak config and routes, so `--gtest_shuffle` and `--gtest_repeat` fail spuriously. Use `ScopedConfigUpdate` or a reset in `SetUp`; then shard the largest binaries.
- **CI duration budget**: warn when a binary exceeds 10 s in Debug (`GTEST_OUTPUT`).

### Low priority

#### Remaining duplicated tests

Rules for a reduction pass:

- Merge into tables rather than delete: only literal repeats and assertion subsets can go.
- Compare line and branch coverage per file before and after (rvalue overloads are the usual loss).
- Search `docs/` for each removed test name, and run the whole binary after a merge.

| Test file | What to merge |
| --- | --- |
| `http2-protocol-handler*_test.cpp` | Same route feature repeated per handler kind (keep `AsyncHandler*DeferWork*`) |
| `tests/http-core_test.cpp` | `HttpResponseWriterFailures`, `SendFile*`, CORS preflight and streaming, HEAD `Content-Length`, 408, rate limit pairs |
| `router_test.cpp` | `CatchAll*`, `Overwrite*`, `AllowedMethods*`, constraint fallbacks, patterns that throw |
| `http-client-core_test.cpp` | Redirects, `StatusRetry*`, trailers |
| `upgrade-handler_test.cpp` | `ValidateWebSocketUpgrade_*` tables |
| `hpack_test.cpp` | Invalid field decoding, never / without indexing |
| `http2-connection_test.cpp` | Frame validation errors, `PriorityChain*` |
| `http-request-view_test.cpp` | Header merging, rejected requests, `MakeResponse*` |
| `static-file-handler_test.cpp` | `MultiRange*`, `Conditional*` |
| `multipart-form-data_test.cpp` | Accepted and rejected bodies |
| `server-config-loader_test.cpp` | CORS policies, save formats, duration round trips |
| `tls-ticket-key-store_test.cpp`, `route-constraint_test.cpp` | Failure cases, regex and malformed patterns |
| `tests/http-compression_test.cpp` | `DirectCompression_*`, negotiation results |
| `websocket-handler_test.cpp`, `websocket-frame_test.cpp`, `websocket-deflate_test.cpp` | UTF-8, rejected frames, header sizes, deflate offers and responses |
| `http-request_test.cpp` (client), `http1-response-parser_test.cpp` | Redirect resolution, rejected responses, `Connection` tokens |
| `http-response_test.cpp` | File payload offsets, HEAD, compression bypass |
| `tests/http2-core_test.cpp`, `tests/http-routing_test.cpp` | `Http2Streaming.*`, async body not ready |
| `tests/http-additional_test.cpp`, `tests/http-errors_test.cpp` | Epoll error cases, shared table drivers |
| `timestring_test.cpp` and other value tables | Tables, without dropping values |

Also:

- Per-codec encoder / decoder tests: typed tests. HTTP/1.1 and HTTP/2 client scenarios: parameterize on the protocol.
- Header validation and "default config is valid" tests repeated per config object.
- Range, conditional, CORS, HTTPS redirect and parsing errors are tested in full at both unit and integration level.
- HTTP/1.1 and HTTP/2 pairs can move to `tests/http-protocol-parity_test.cpp`.
- Boilerplate helpers: parsed response from a request, `test::sendAndCollect`, the `StaticFileHandlerTest` request sequence; one convention for table tests.
- Split by theme the largest files (`tests/http-core_test.cpp`, `http-response_test.cpp`, `http-client-core_test.cpp`, `http2-connection_test.cpp`).
- Commit in `scripts/` the tools finding candidates (body similarity clustering, per-test edge coverage).

## Upstream dependencies

### QuickJS-ng

Pinned to `332a0b77`: master `d06a85c1` plus [quickjs-ng#1949](https://github.com/quickjs-ng/quickjs/pull/1949) (parser crashes on memory exhaustion). Module use-after-free fixes are on master only, so `AERONET_QJS_MODULES` disables modules with an installed version older than 0.19.0.

- When #1949 merges, pin its merge commit. When a release has all the fixes, download it, adjust the module gate and check the vcpkg port. Recheck `kToCStringLeaksOnFailure` whenever the pin moves.
- To propose upstream:
  - a native method whose lazy creation runs out of memory is dropped for good (`JS_AutoInitProperty()`);
  - `JS_ToCStringLen2()` leaks the string when its allocation fails (still leaks in the `JSON.parse()` of page scripts).

### lexbor

v3.0.1 is the latest tag. Fixed on master only: decoders dropping a byte on a full buffer, and crashes, use-after-free and leaks on allocation failures.

To propose upstream (aeronet works around them):

- `lxb_css_parser_init` leaks its tokenizer on a later failure;
- attribute lookup is linear per element, and name tables never grow and hash without a seed ([parsing limits](modules/html.md#parsing-limits));
- `lxb_html_interface_clone()` truncates fragments and CDATA sections, copies `user` pointers and loses qualified names.

When a release has the master fixes:

1. bump the URL and `AERONET_LEXBOR_MIN_VERSION`, update [HTML parsing](modules/html.md), run the html tests in Debug;
2. remove the decoder workaround of `html-encoding.cpp`, rerun the encoding tests;
3. fail every allocation of document construction and parsing in the tests, also through `lexbor_memory_setup()` for the ASAN legs;
4. check the vcpkg and Conan Center versions (3.0.0 has a heap overflow): older ones keep needing the workarounds.

## Design notes

Summaries of the studies of 2026-11. The full text (measurements, probes, ownership rules, kernel feature tables) is in the git history: `git show 82402d2d:docs/ROADMAP.md`.

### Linux `io_uring` backend - design study

Not implemented. **Do it in stages, and expect to stop after the first one.**

**Measured ceiling** (probe on a Zen 5 laptop, not aeronet): +3.2 to +3.6% on HTTP/1.1 keep-alive, +7% on connection churn, about -3% at 8 connections, about nothing for multiplexed h2c and TLS. Ring sends lose (-3 to -4%). The estimated cost is 1,500 to 2,000 lines and a second input path to keep correct.

**Design, if pursued** (hybrid):

- The ring is the loop's wait and the input of plain connections (single-shot `recv` with provided buffers, copied into `inBuffer`). Epoll is nested in the ring; output, TLS, files, timers, tunnels and `HttpClient` stay as they are.
- `user_data` carries a per-fd generation: an armed `recv` outlives `close()` and can deliver the old peer's bytes under a reused fd. `recv`s are armed only right before submission.
- Kernel 6.1 minimum, raw UAPI (no liburing), one ring per loop thread, no SQPOLL, restricted operations.
- Off by default at both levels (`AERONET_ENABLE_IO_URING`, `HttpServerConfig::ioBackend`), falling back to epoll with one log line.
- AddressSanitizer does not see kernel writes: buffer lifetime must hold by construction.

**Stages**:

0. Measure only: the epoll quick wins first, then the probe on GitHub-hosted runners. **Go** only at +8% requests/s on plain keep-alive (100 connections) or +12% connections/s on churn, with 8 connections not below -2%.
1. Ring wait and input. Merged only with at least +5% on both scenarios, no other scripted scenario more than 1% below epoll and no p99 more than 5% above.
2. Multishot accept (+5% more on churn).
3. Each gated by its own measurement: registered files, `SEND_ZC`, TLS memory BIO (measure it on epoll first).

**Open questions**: ceiling and io_uring availability on CI hardware, buffer pool size at 10k connections, delayed socket release on close, visibility of ring operations to security tools, and whether to decide IOCP first.

### Asynchronous reads of cold files

Not implemented. `pread()` and `sendfile()` run on the loop thread, in the static file handler, `flushFilePayload()` and `sendPendingFileBody()`. Measured cold on a laptop NVMe: 83 µs for 16 KiB, 778 µs for 2 MiB (warm: 1 to 54 µs).

**Design**: an `internal::FileReader` backed first by a thread pool (portable, no kernel feature), and by io_uring only if it later wins on CPU.

- Detect misses without blocking: `preadv2(RWF_NOWAIT)` for reads, `cachestat()` (Linux 6.5) before `sendfile()`.
- An in-flight read owns its buffer and `File`; a connection close only orphans it (generation check).
- A missed inline file becomes a file payload. HTTP/1 pauses the connection output; HTTP/2 pauses that stream only.
- Bounded: one read per file send, 256 KiB chunks, a byte limit per loop beyond which reads stay synchronous.

**Stages**:

- F0: measure the p99.9 of hot requests with cold file requests alongside. Stop if it stays within twice the hot-only run at 10 cold requests per second.
- F1 (HTTP/1), then F2 (HTTP/2): merged only if hot p99.9 is at least halved at 10 and 100 cold requests per second, with warm files within 1% and no loss of cold throughput.
- F3: io_uring reader, only with 20% less CPU per miss than the pool.
- F4: cold `open` / `stat`, only if F0 shows they matter.

**Open questions**: latencies of cloud and network storage, small compressed files, sharing the `deferWork()` pool or not, macOS and Windows.
