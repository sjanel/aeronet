# aeronet Roadmap - Planned / Not Implemented

Sorted by category, then by priority.

- [Features](#features)
- [Performance](#performance)
- [Security and robustness](#security-and-robustness)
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

- **`TE: trailers`**: a client config flag to send it (`TE` is reserved today), with `Connection: TE` in HTTP/1.1.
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

- **Next.js sites**: scripts empty a server-rendered page (seen on a Nintendo Store product page, Next.js 16.4.1). The first four items restore its content; in order of impact:
  1. `HTMLSelectElement.options`, `selectedIndex`, `selectedOptions`, `multiple`, `selected`, `defaultSelected` (also `defaultValue` and `defaultChecked` of `<input>`): React reads them, and the `TypeError` unmounts the whole root;
  2. `Node.isEqualNode()`, called by the head manager of the pages router;
  3. fail prefetches at once (`Purpose` / `Sec-Purpose: prefetch`): `IntersectionObserver` reports everything as visible, and about a hundred prefetches exhaust `maxScriptMemory`;
  4. a minimal `Range` with `createContextualFragment()` (used by the OneTrust cookie banner), `document.implementation.createHTMLDocument()`, `DOMParser`;
  5. locale data in `Intl` (a CLDR subset, optional): the en-US formats cause hydration mismatches;
  6. not needed by that page: `document.scripts`, `forms`, `images`, `links`, `createTreeWalker()`, `window.getSelection()`.
- **Web APIs**:
  - `MutationObserver` records (it never calls back), `WebPage::waitForSelector()`;
  - default actions of clicks and form input (links, checkboxes, submission), which need `POST` navigations and a form `value` apart from the attribute;
  - import maps, JSON modules, `crossorigin` credentials of `import()`;
  - `redirect: 'manual'` and `'error'`, a preflight cache;
  - `Blob`, `FormData`, streams (`Response.body`).
- **JavaScript in the Conan package**: contribute a QuickJS-ng recipe to Conan Center, or support Bellard's QuickJS.
- **Initial GC threshold**: a larger one saves 30 µs on the first use of the network APIs, but lets garbage grow near `maxScriptMemory`.
- **CDP driver** (optional): drive Chrome or Lightpanda over the [WebSocket client](protocols/websocket-client.md).

#### Long-term

- **HTTP/3 / QUIC**: not recommended in the near term. It replaces the transport (UDP, own loss recovery, QPACK), so it means wrapping an existing stack, a heavy dependency. If it becomes strategic, start with a time-boxed spike giving a go / no-go: dependency (`ngtcp2` + `nghttp3`, `quiche`, `lsquic`), integration of UDP and timers in the event loop, and reuse of the handler API.

## Performance

None of these gains is proven: measure before changing code.

### Medium priority

- **Cold file reads** block the whole event loop for 80 µs to 0.8 ms per page-cache miss: [design notes](#asynchronous-reads-of-cold-files).
- **HPACK dynamic table insertion stall**: with indexed fields whose value changes each response, `HpackDynamicTable::add()` is 1.3% of retired ops but 9% of cycles (Zen 5, h2c). The cost sits right after the `Header` constructor reusing the evicted buffer, with no realloc. Check in order: building the entry in place in `_entries`, sampling skid (IBS), the memmove of `evict()`. Judge with `BM_HpackEncodeResponsesOverflowingDynamicTable`, `http_bench2-request`, then `/headers` end to end.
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

### High priority

- **Fuzzing** with [FuzzTest](https://github.com/google/fuzztest) (libFuzzer gets bug fixes only), opt-in (`AERONET_BUILD_FUZZ_TESTS`, Linux + Clang), in `fuzz/`.
  - **Infrastructure**: done ([Fuzzing](development/testing.md#fuzzing)): unit-test mode in CI, fuzzing nightly, first target the HTTP/2 frame header.
  - **Properties** beyond crashes: same result for any split of the input into reads, round trips, bounded buffers. Each finding becomes a regression test.
  - **HTTP/1.1**: done: `initTrySetHead`, the whole `Http1Pipeline` through the in-memory `Http1ProtocolLoopback`, client `Http1ResponseParser`. 8 bugs fixed.
  - **HTTP/2**: done: frame parsers, HPACK against the RFC 7541 model of the unit tests, `Http2Connection` as server and client with structured frame sequences, the whole server through `Http2ProtocolHandler`. Next: h2c with prior knowledge, nghttp2 as a second HPACK oracle.
  - **WebSocket**: `ParseFrame`, UTF-8 against a scalar reference, `WebSocketHandler::processInput` (fragmentation, permessage-deflate bombs), upgrade handshakes.
  - **Later**: HTTP/1.1 vs HTTP/2 parity, multipart, Range, cookies, JWT, SIMD vs scalar kernels, OSS-Fuzz.

### Medium priority

- **Proxy-based fault injection** (Toxiproxy or a small harness): latency, connection cuts, truncation and partial writes on full binaries, without privileges. Nightly, non-blocking for PRs.
- **Web pages**: a list of allowed origins, fuzzing of the bindings, an out-of-process sandbox (seccomp, landlock).

### Low priority

- **`tc netem` between network namespaces** (`tests/e2e/`): retransmits, delayed ACKs, zero windows. Privileged, so nightly only, keeping pcap and logs to reproduce failures.

Known limit of the existing `FaultInjectingTransport` tests: a simulated read `EAGAIN` hangs an integration test (no new edge with `EPOLLET`), so it is tested at unit level only.

## Tests and CI

Goals: every test binary well under 10 s in Debug, each behaviour tested once at the cheapest layer plus one integration scenario, no loss of coverage or assertions.

### Medium priority

#### Slow tests

`http2-connect_test` is the next binary to speed up (10 s).

- **Dead waits**:
  - `recvWithTimeout` with its default 500 ms and no expected size (81 calls);
  - `recvWithTimeout(fd, 1000ms)` before `WaitForPeerClose` (`HttpResponseDispatchErrors.*`, `Http1WriterTransport.*`, `HttpTlsNegative.PlainHttpToTlsPortRejected`): use `RecvUntilEnd`;
  - private servers keeping the 500 ms `pollInterval` (`http-server-lifecycle_test`, `HttpServerMove.*`, probably `HttpTlsMoveAlpn.*`);
  - `HttpKeepAlive.StalledReaderIsClosedAfterKeepAliveTimeout`: use `test::WaitForPeerToLeaveEstablished`;
  - `HostResolverTest.CancelDropsQueuedResolutions` and `DestructionDoesNotWaitForResolutionsInProgress`;
  - unexplained 0.25 s and 0.5 s plateaus (`HttpRouting.AsyncHandler*WithBodyNotReady`, `HttpClientTls*`, `HttpClientMtlsTest`, `Http2ConnectTest`).
- **Real time**, needing an injectable clock or sub-second intervals: `HttpTlsHandshakeCallback.RefillsRateLimitAfterInterval`, `TlsTicketKeyStoreTest.RotateExceedsMaxKeysPopsBack`, `HttpTlsSessionTickets.AutoRotation*`, `HttpDate.ChangesAcrossSecondBoundary`.
- **Too much work**: `TlsContextTest.EveryAllocationFailureDuringConstructionThrowsCleanly` (4 s), `HttpCodecCompression.TryCompressResponseStressWithDifferentScenarios` (pairwise combinations), `WebSocketUtf8.*` (smaller sample in Debug), large payloads of `ProtocolParity`, `HttpClientSinkE2ETest` and `HttpClientCompressionE2E`.
- **Leave alone** without deterministic hooks: `ZerocopyMode.*`, `HttpBackpressure.*`, `HttpKeepAlive.*`, `WebSocketTimeouts.*`, the inactivity and ping timeout tests.
- **What worked before**: waiting on `/proc/net/tcp` states instead of sleeping, `GetAddrInfoHold` instead of delays, `TCP_NODELAY` on test clients (look for tests all at 40-45 ms), faster readers where the pace is not asserted.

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
