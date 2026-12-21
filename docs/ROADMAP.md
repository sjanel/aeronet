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
- **HTTP/1.1 single-message write fast path**: `ConnectionIo::writeMessage()` builds a 2-element `{firstBuffer(), secondBuffer()}` span and dispatches through `Transport::write(span)` even when `secondBuffer()` is empty (the common inline-body response). On user-space TLS, `TlsTransport::write(span)` allocates a 16 KiB `record` stack buffer and copies every response under 16 KiB into it because `bufIt + 1 != buffers.end()`; on plain sockets, `SocketTransportState::socketWrite(span)` sets up a 64-entry `iovec` array instead of taking `SendAll()`. Dispatch single non-empty buffers to `Transport::write(std::string_view)` and skip trailing empty buffers in `TlsTransport::write(span)`.
- **HTTP/1.1 request head parsing and framing lookups**: after inserting all headers into `_headers` (`SvToSvMap`), `HttpRequestView::initTrySetHead()` and `Http1Pipeline` run 6 `find()` calls per request (`host`, `content-length`, `transfer-encoding`, `accept-encoding`, `expect`, `connection`, plus `content-encoding` with a body). Header names are scanned twice (`tolower()` then `IsValidHeaderName()`), values are validated byte-by-byte (`IsValidReceivedHeaderValue()`, unlike HTTP/2's 8-byte SWAR `IsValidHTTP2HeaderValue()`), `decodePath()` makes 3 passes over plain ASCII paths (`url::DecodeInPlace()` rewrites every byte even without `%`), and `resetBodyState()` + `finalizeBeforeHandlerCall()` invoke `noinline` `SvToSvMap::clear()` 5 times on empty maps (`_trailers`, `_pathParams` x2, `_queryParams` x2). Benchmark capturing well-known framing headers (or a presence bitmask) during the single parse pass, combining name / path / value scans, guarding empty clears, and whether a small flat header list beats eagerly hashing all headers into `SvToSvMap` for 4 to 16 headers.
- **HTTP/1.1 response buffer recycling**: every `HttpRequestView::makeResponse()` allocates a `RawChars` via `malloc` and `ConnectionIo::queueData()` frees it immediately after a synchronous `send()` (or after `OutputQueue::CanMerge()` copies it when pipelining). Mirror `ConnectionIo::_lentInBuffer` on the send path with a small per-reactor freelist of non-zerocopy `RawChars` buffers (capped at `kMaxIdleBufferCapacity`) reused by `makeResponse()`.
- **HTTP/1.1 streaming chunks without copy or allocation**: `Http1WriterTransport::emitData()` allocates a fresh `RawChars` and copies the entire chunk payload (`hex\r\n` + `data` + `\r\n`, or `RawChars(data)` for fixed-length) before `queueData()` writes and frees it. When no output is queued on the connection, write `{stackHexCRLF, data, CRLF}` directly via gather I/O and allocate / copy only an unsent tail on partial writes.
- **HTTP/2 stream lookup and layout**: benchmark lookup, DATA / WINDOW_UPDATE and close churn from 1 to 10k streams, then choose between the flat hash map, a recent-stream cache, denser indexing and a hot / cold split.
- **HTTP/2 synchronous-stream fast path and `StreamRequest` reset**: on every synchronous `END_STREAM` request, `Http2ProtocolHandler::onHeadersDecoded()` inserts and erases an entry in `Http2ProtocolHandler::_streams`, probes `Http2Connection::_streams` 6 times for the same `streamId` (`handleHeadersFrame()`, `responseExceedsPendingLimits()`, `prepareSendHeaders()`, `sendResponse()`, `prepareSendData()`, `finalizeSendClosedStream()`), and triggers a guaranteed-miss `_streams.find()` in `onStreamClosed()` after `closeAnsweredStream()` already erased it. `StreamRequest::clear()` also constructs a stack `HttpRequestView`, swaps 4 `SvToSvMap`s, move-assigns it over `request`, and destroys it on every stream (dropping `_headers` above `kMaxRecycledMapBuckets = 64`). Benchmark a connection-embedded request fast path for synchronous `END_STREAM` streams (skipping `Http2ProtocolHandler::_streams` unless deferred, async, or CONNECT), passing `Http2Stream&` across `sendResponse()` / `sendHeaders()` / `sendData()`, and resetting `HttpRequestView` in place.
- **HTTP/2 HPACK decode / encode fast paths and dynamic table arena**:
  - Decode: `HpackDecoder::lookupIndex()` returns `plainNameHash = 0` for static table entries (indices 1 to 61), forcing runtime `CityHash{}(name)` and `IsConnectionSpecificField()` on every static-indexed regular header or static-indexed literal name, while `PseudoHeaderIndex()` linearly scans 6 `string_view`s even for static indices 1 to 14; `Http2ProtocolHandler::onHeadersDecoded()` then runs 3 `SvToSvMap::find()` probes (`host`, `content-length`, `accept-encoding`, plus `expect` when `!endStream`) on every request even when absent. Precompute a 61-entry static metadata table (hashes, pseudo-header enum, framing-header flags) and capture framing-header views / presence bits during decode.
  - Encode: `Http2Connection::sendHeaders()` formats `:status` into 3 ASCII chars and loops over 7 static entries instead of a 1-byte static-index fast path (`0x88` to `0x8E` for `200/204/206/304/400/404/500`); `sendResponse()` and `Http2WriterTransport::emitHeaders()` copy the 37-byte `date` header into `response._data` only for `HeadersView` (`memchr` + `SearchCRLF`) to re-parse it and `HpackEncoder` to re-lookup the same 1-second value on every response (cache the current second's dynamic-table serial); `EncodeString()` runs `EncodeHuffmanIfShorter()` even on strings of length <= 2 (which cannot shrink with 5-bit minimum codes).
  - Dynamic table: `HpackDynamicTable` allocates one `malloc` / `realloc` / `free` buffer (`http::Header`) per entry and periodically compacts `vector<Entry>`; benchmark a contiguous circular byte ring buffer (4 KiB default, L1-resident) for both encoder and decoder.
- **HTTP/2 zero-copy flow-controlled responses and single-frame request bodies**: in `Http2ProtocolHandler::sendPendingStreamingBody()`, only the last chunk transfers `pending.storage` zero-copy; every earlier chunk exceeding the peer window (e.g. bodies > 65,535 B, including `bodyStatic`) calls `Http2Connection::sendData(streamId, chunk, false)`, allocating a fresh `RawBytes` and copying the entire chunk. On the inbound path, `prepareForRequestBody()` eagerly `reserve()`s `streamReq.bodyBuffer` and `onData()` copies the payload from `inBuffer` even when the whole body arrives in a single `DATA(END_STREAM)` frame (`<= maxFrameSize`). Share ownership of `pending.storage` across `OutputBlock`s (or pass static views unowned for `bodyStatic`), and defer `bodyBuffer.reserve()` to multi-frame bodies so synchronous single-frame requests read directly from `inBuffer` (copying only if an async handler suspends).
- **HTTP/2 file-chunk buffer recycling and small-file inline read**: `Http2ProtocolHandler::sendPendingFileBody()` allocates a fresh `RawBytes` of up to 256 KiB (`malloc` -> `mmap` / page faults / `munmap` above glibc's 128 KiB threshold) on every chunk right after `onOutputWritten()` frees the previous `OutputBlock`, and for small files (`<= kMaxInlineDataFrameCopySize`, 1024 B) reads into a fresh `RawBytes` only for `sendData()` to copy it into `_outputBuffer` and free it. Recycle a small pool of chunk buffers across `OutputBlock`s (and for `Http2WriterTransport::emitData()` > 1 KiB chunks), and read small files directly into `_outputBuffer` (as the client's `sendDataInline()` path does).
- **HTTP/2 TLS-record-aligned DATA framing**: RFC 9113's default `maxFrameSize` (16,384 B) equals `TlsTransport::kMaxRecordPlainSize`, so the 9-byte DATA frame header (`9 + 16384 = 16393`) shifts every frame across two TLS records. On user-space TLS (`h2`), `TlsTransport::write(span)` copies 100% of every large `OutputBlock` into its 16 KiB stack `record` buffer and emits misaligned / trailing runt TLS records (extra `SSL_write_ex` encryption and syscall per 16 KiB response, higher per-frame TTFB). Benchmark sizing DATA frames on user-space TLS connections to fit TLS record boundaries (e.g. `kMaxRecordPlainSize - FrameHeader::kSize`, aligning the first DATA frame behind `HEADERS`).
- **HTTP/1.1 client zero-copy reused requests (`HttpClient::request(const HttpRequest&)`)**: both `request(const HttpRequest&)` overloads (buffered and `ResponseBodySink`, including `aeronet_client`'s reused-request benchmark loop) unconditionally call `req.finalizeHeadersAndBody()`, which deep-copies the entire `HttpRequest` (`HttpMessage::copyFrom()`: `malloc` + `memcpy` of head + inline body, or a full `HttpPayload` copy for captured bodies) and frees it on return. On the common path (no direct compression to finalize, no `requestCompression`, no `417` retry stripping `Expect`, no redirect rewrite), `req` is never mutated (`Http11RequestWriter::write()` and `exchangeForHttp2()` already take `const HttpRequest&`; only `ConnectTCP()` / `hostCStr()` transiently null-terminate the host via `TempCStr`). Borrow `const HttpRequest&` through `requestProcess()` / `requestUncached()` / `performExchange()` with lazy copy-on-write on mutation and a stack host buffer for `TempCStr`, eliminating one allocation + full request/body copy per reused request (also benefiting HTTP/2).
- **HTTP/1.1 client response head assembly, `HttpResponse` initial sizing, and redundant `Content-Encoding` scan**: `exchangeForHttp11()` default-constructs `HttpResponse resp`, allocating `kHttpResponseMinInitialCapacity` (71 B) with 54 B already occupied (including the 37-byte unused server `Date` slot), leaving only 17 B of slack. Setting a reason phrase (e.g. `"OK"`) validates it three times (`IsValidReceivedHeaderValue()` in `ParseStatusLine()`, `IsValidHeaderValue()` in `parseResponse()`, and again inside `resp.reason()`) and `std::memmove`s the 41-byte `Date` slot + `DoubleCRLF`; every response with a `Date` header immediately `realloc`s on header #1 (71 -> 142 B), and multi-header responses (`headers`) trigger 3 to 4 `realloc`s plus one out-of-line `HeaderAddLineUnchecked()` per field. Header names are scanned twice (`tolower()` then `IsValidHeaderName()`) and values byte-by-byte (`IsValidReceivedHeaderValue()`). On every uncompressed response when decompression is enabled (the default), `Http1ResponseParser::installBody()` also calls `resp.headerValueOrEmpty(http::ContentEncoding)` (`HeadersLinearSearch()` across all response headers) even though `_headerFlags.hasContentEncoding` already recorded absence (`ResponseStreamer::startResponse()` repeats the same scan). Gate the `Content-Encoding` lookup on `_headerFlags.hasContentEncoding` (passing it to `ResponseStreamer::startResponse()`), pre-size `resp` from the received head (writing status + validated reason without re-validation or the 41-byte `memmove`), and benchmark single-pass name lower-casing + validation and 8-byte SWAR header-value validation (like HTTP/2's `IsValidHTTP2HeaderValue()`).
- **HTTP/1.1 client large-response reads, `Content-Length` pre-reservation, buffered chunked retention, and small-body rotation**:
  - `Http11ResponseReader::read()` always caps `ReadAppend()` at `minReadChunkBytes` (default 16 KiB) even when `responseBuffer.availableCapacity()` and `_parser.bufferedBodyRemaining()` are much larger: a 1 MiB `large-get` forces at least 65 `recv()` syscalls and 65 `parse()` round-trips even with a 1 MiB buffer already allocated. On a cold or shrunk `responseBuffer`, `GrowForAppend()` only caps doubling at `remaining + bytes` and never pre-reserves known `Content-Length`, causing 7 `realloc` + copy cascades (`16 KiB` -> `1 MiB`) after the head already announced the exact body size.
  - For buffered chunked responses (`!_streaming`), `discardStreamed()` is never called, so `_responseBuffer` retains and reallocates the entire raw wire response alongside `_bodyBuf` (2x peak RAM, kept only because `_contentTypeOff` views `_responseBuffer` and `lineLimit()` reads `_pos - _bodyStart - dataBytes`); `parseChunkedBody()` also calls `_bodyBuf.append()` right after `GrowForAppend()` instead of `unchecked_append()`.
  - For small buffered chunked or compressed responses, `_bodyBuf` / `_decode.pOut` have `capacity <= 2 * body.size()`, so `InstallBodyStorage()` allocates a tiny `replacement`, grows `resp._data` for `EmbeddedPayload::kMaxFootprint`, and moves a separate tiny heap block instead of inlining bodies below `minCapturedBodySize`.
  - Benchmark reading up to `min(availableCapacity(), bufferedBodyRemaining())` (bounded by a larger cap, e.g. 64 to 256 KiB) in `BodyLength`, pre-reserving `responseBuffer` from `Content-Length` up to a safe cap, discarding consumed chunk bytes from `_responseBuffer` during buffered chunked parsing (copying `Content-Type` and tracking `_framingBytes`), and gating `InstallBodyStorage()` rotation on `minCapturedBodySize`.
- **HTTP/1.1 client keep-alive hot path: MRU pool slot, redundant clock reads, and single-fd poll timeout**: every pooled HTTP/1.1 exchange hashes `req.originKey()` twice in `_idle` (`_idle.find()` in `acquireConnection()`, then `_idle.try_emplace()` in `releaseConnection()`), calls `SteadyClock::now()` 6 times (`acquireConnection()`, `performExchange()`, `waitExchangeEvents()` even when `inactivityTimeout >= requestTimeout` (the default), pre- and post-poll checks in `waitEvents()`, and `releaseConnection()`), and waits through `EventLoop::poll()` with a fixed 25 ms `PollTimeoutPolicy` (`CreatePollTimeoutPolicy`, waking up every 25 ms on slower WAN responses and calling `_timeout.update()` on every poll, with a 64-entry event buffer for 1 fd). Benchmark a 1-entry MRU active-connection slot on `HttpClient` (skipping both `_idle` hash lookups and `vector` pop/push on same-origin bursts), sharing one `now` timestamp across acquire / deadline setup while skipping `waitExchangeEvents()`'s clock read when `inactivityTimeout >= requestTimeout`, and passing the exact remaining deadline to single-fd polling.
- **HTTP/2 client frame-read cursor, 16 KiB frame-straddling `memmove`, and read-loop churn**: default `HttpClientConfig::minReadChunkBytes` (`16384`) equals the default `SETTINGS_MAX_FRAME_SIZE`, which is 9 bytes smaller than a full DATA frame (`FrameHeader::kSize + 16384 = 16393` B). `Http2ClientEngine::readAndProcess()` caps every `ReadAppend()` at `_minReadChunkBytes` even when `_inBuf.availableCapacity()` is larger, so every full DATA frame straddles two reads and `processBufferedInput()` calls `_inBuf.erase_front()` (`std::memmove` of ~16 KiB of partial-frame tail) after every single frame (~1 MiB of wasted `memmove` on a 1 MiB download). `readAndProcess()` also returns to `exchangeForHttp2()` after every consumed frame even when `!conn.hasPendingOutput()` and `!responseComplete()`, causing the next iteration to re-run `_conn.processInput()` on the exact same incomplete prefix for 0 bytes consumed before reading more. Maintain a read offset cursor on `_inBuf` (compacting only when empty or low on trailing capacity), read at least `maxFrameSize + FrameHeader::kSize` (or up to `availableCapacity()` / 64 KiB), and keep reading inside `readAndProcess()` while `!responseComplete() && !conn.hasPendingOutput()` without re-parsing an unchanged partial frame.
- **HTTP/2 client response body assembly and small-body double allocation**: unlike HTTP/1.1 (where `ReadAppend()` grows `responseBuffer` to >= 16 KiB so small bodies take the inline branch of `Http1ResponseParser::InstallBodyStorage()`), HTTP/2 reads into `_inBuf` and appends only body bytes to `_bodyBuf` (`client.responseBuffer()`). For every small response (`small-get`, `headers`, `json`), `_bodyBuf.capacity()` stays equal to the small body size (`capacity - body <= body`), so `InstallBodyStorage()` allocates a fresh `RawChars replacement(owner->capacity())`, installs `EmbeddedPayload` in `resp._data`, and moves the tiny buffer as a captured payload - paying 2 `malloc` + 2 `free` and an extra `_inBuf` -> `_bodyBuf` copy per small response. For larger known-length responses, `Http2ClientEngine::receiveBody()` never pre-reserves `_bodyBuf` from `_contentLength`, triggering repeated exponential `realloc`s and slack capacity rotated into `HttpResponse`. Gate `InstallBodyStorage()`'s capture rotation on a minimum body size (e.g. `minCapturedBodySize`), copy single-frame small `DATA(END_STREAM)` bodies directly from `_inBuf` into `resp._data` when uncompressed and not streaming, and pre-reserve `_bodyBuf` from `_contentLength` (bounded by a cap) for multi-frame bodies.
- **HTTP/2 client response header decoding without `SvToSvMap` or join-then-split**: for `HpackDecoder::Messages::Responses`, `HpackDecoder::decode()` hashes every name with `CityHash`, inserts into `DecodedHeaders::headers` (`SvToSvMap`), copies dynamic-table entries into `ObjectArrayPool<char> storage`, and sorts / joins repeated headers into `storage` with `'\n'` (`_deferredJoins`). `Http2ClientEngine::onHeadersDecoded()` never looks up by key: it immediately iterates the map, scans every value with `lines.find('\n')` to split repeated headers back apart, and copies every field again into `HttpResponse::_data` via `HeaderAddLineUnchecked()` without reserving from `decodedHeaders.namesAndValuesSize` (causing multiple `resp._data` reallocs above 125 B). `exchangeForHttp2()` then linearly scans `resp._data` via `resp.headerValueOrEmpty(http::ContentEncoding)` on every uncompressed response even though `addHeadField()` already visited every header. Short term: pre-reserve `resp` from `decodedHeaders.namesAndValuesSize` and record a `_hasContentEncoding` flag in `addHeadField()`. Longer term: benchmark a direct / streaming response decode path in `HpackDecoder` writing straight into `HttpResponse` (using a `bool` duplicate check for `content-length` and `AppendContentCodings()` for `content-encoding`), bypassing `SvToSvMap`, `ObjectArrayPool` staging copies, and `_deferredJoins`.
- **HTTP/2 client zero-copy uploads, coalesced `HEADERS` + `DATA` flushes, and 64 KiB batching**: in `ClientConnection::exchangeForHttp2()`:
  - `engine.flushOutput()` runs right after `conn.sendRequestHeaders()`, before queuing the first `DATA` frame (and again before request trailers), splitting every POST/PUT into at least two `send()` / `SSL_write_ex()` syscalls and TLS records / TCP packets under `TCP_NODELAY` (unlike HTTP/1.1's `writeAll(head, body)`).
  - In-memory request bodies > `kMaxInlineDataFrameCopySize` (1024 B) call the non-owning `conn.sendData(streamId, chunk, endStream)`, which `malloc`s a fresh `RawBytes`, copies the chunk, writes it synchronously, and frees it in `onOutputWritten()`, even though `const HttpRequest& req` outlives `flushOutput()`.
  - `chunkSize` clamps with `peerSettings().maxFrameSize` (16 KiB), making `kMaxDataBytesPerFlush` (64 KiB, meant to amortize 4 frames per flush) dead code and forcing one `sendData()` + `flushOutput()` per 16 KiB frame (both memory and file uploads).
  - `Http2ClientEngine::flushOutput()` always calls `getPendingOutputFragments()` and `transport.write(span)` even when `_outputBlocks` is empty (every GET, small POST, file chunk via `sendDataInline()`, and `WINDOW_UPDATE` / `SETTINGS ACK`), paying `TlsTransport::write(span)`'s 16 KiB stack `record` buffer and `socketWrite(span)`'s 64-entry `iovec` setup.
  - Benchmark coalescing `HEADERS` + initial `DATA` (+ trailers when fitting) into one flush, passing unowned views over `req`'s body into `OutputBlock` (calling `discardPendingOutput()` on error), letting in-memory `OutputBlock`s and batched `sendDataInline()` file chunks use the full `kMaxDataBytesPerFlush` batch, and dispatching single-buffer flushes (`!hasOutputBlocks()` / `fragments.size() == 1`) directly to `transport.write(std::string_view)`.
- **TCP cork policy**: count packets and syscalls with and without `TcpCorkGuard`. Without `TCP_NODELAY` nothing is corked, so files above `inlineFileThresholdBytes` can wait 40 ms for an ACK. Corking them removed the waits up to 140 KB, but gave 64 KiB files a p99 of 36 ms (1.1 ms without): understand that first.

### Low priority

#### CPU and memory

- **`Connection: close` and HTTP/1.0 response finalization**: `HttpRequestView::makeResponse(body)` allocates exact head + body capacity without room for `connection: close` / `connection: keep-alive`. `HttpMessage::finalizeForHttp1()` then triggers a `realloc` and `std::memmove`s the entire inline body (up to 64 KiB for inline static files). Reserve or emit the `Connection` header up front when non-persistence is already known from the request and server config.
- **Static file handler syscalls and path allocations**: every regular file hit in `StaticFileHandler::operator()` allocates `std::filesystem::path` segments in `resolveTarget()` and runs `stat()` (`std::filesystem::status()`), then `File` runs `open(O_RDONLY | O_CLOEXEC | O_NONBLOCK)` + `fstat()` + `DetermineMIMETypeIdx()` (even on a `_headerCache` hit) + `pread()` + `close()`. Build paths in a stack / scratch buffer, open directly (or Linux `openat2(RESOLVE_BENEATH)` on a root dirfd, skipping `canonical()` on misses) so the single `fstat()` classifies regular files vs directories, skip redundant MIME detection on cache hits, and evaluate an opt-in bounded in-memory content cache for hot small files (`<= inlineFileThresholdBytes`).
- **Inline disabled fast path on `TelemetryContext`**: `createSpan()`, `counterAdd()`, and `flush()` are out-of-line calls even when `_impl == nullptr` (default disabled config), yet run on every event batch, `accept()`, `recv()`, request head (`initTrySetHead()`), middleware hook, and `HttpClient` request (`FlushTelemetryOnExit`). Guard `_impl == nullptr` inline in `tracing/tracer.hpp` and forward only enabled calls out of line.
- **Multi-entry `Accept-Encoding` cache**: `EncodingSelector::negotiateAcceptEncoding()` caches only the single last header string (`_cachedAcceptEncoding`), which thrashes under mixed clients (browsers, curl, proxies) and re-parses tokens and q-values on alternating requests. Benchmark a small fixed-size 4 to 8 entry cache (no allocation).
- **Lazy peer IP formatting**: `ConnectionState::initializeStateNewConnection()` runs `::inet_ntop()` + `memchr()` into `ConnectionInfo::clientAddressBuffer` on every `accept()`, even when `req.clientAddress()` is never read. Store the raw `in_addr` / `in6_addr` in a union with `clientAddressBuffer` (no size growth) and format lazily on first read.
- **HTTP/2 `flushPendingSends()` and `_pendingSends` scaling**: `_pendingSends` (`vector<uint32_t>`) pays O(N) `erase()` on completion, O(N) `find()` + `erase()` in `releasePendingSend()`, and O(N) `rotate()` on credit exhaustion. `flushPendingSends()` also keeps scanning all remaining streams (`_streams.find()` per stream) after `_connectionSendWindow` hits 0 just to clear `waitsForOutput`, and `processInput()` / `onOutputWritten()` invoke it even when connection credit is 0. Use a ring / deque (or intrusive list), track waiting-for-output streams separately, and exit early when `_connectionSendWindow <= 0`.
- **HTTP/2 `OutputBlock` continuation headers and fragment passes**: every multi-frame `OutputBlock` (> 16 KiB) heap-allocates `_continuationHeaders` (`RawBytes32`, e.g. 27 to 135 B) per response or file chunk, and `Http2Connection::getPendingOutputFragments()` makes two passes over `_outputBlocks` executing runtime 64-bit integer divisions (`frameCount()`) in each pass. Cache `_frameCount` once and replace small per-block `_continuationHeaders` allocations with inline storage or a reusable connection scratch buffer.
- **HTTP/2 maintenance sweep scaling**: `_sweepState.http2Connections != 0U` forces `ConnectionMaintenance::needsFullConnectionMaintenanceSweep()` to return `true` on every maintenance tick (100 ms), scanning all open connections (HTTP/1.1 and HTTP/2), while `Http2ProtocolHandler::onSweep()` scans every entry of `_streams` on each tick. Schedule HTTP/2 connection and stream deadlines into the existing O(expired) `KeepAliveDeadlineQueue` min-heap (like HTTP/1.1 keep-alive and WebSocket) and track whether any stream has an armed deadline.
- **HTTP/2 async handler resume lookup and flush batching**: `Http2ProtocolHandler::resumeAsyncTaskByHandle()` linearly scans `_streams` (dereferencing `PoolPtr<PendingWork>` per stream) because `PendingUpdates::AsyncCallback` does not carry `streamId`; `dropAsyncTask()` and `hasAsyncWorkInFlight()` also scan `_streams`; and `SingleHttpServer::processAsyncCallbacks()` flushes outbound and restarts the keep-alive window once per callback instead of batching flushes per HTTP/2 connection. Carry `streamId` in `AsyncCallback`, maintain an active async-task counter, and coalesce flushes per connection.
- **HTTP/2 global-header scan and small-response double copy**: for manually constructed `HttpResponse` objects (`!isPrepared()`), `Http2Connection::sendHeaders()` re-parses `pGlobalHeaders` via `HeadersView` and runs a linear `containsCaseSensitive()` scan over response headers per global header (pre-split global headers into views); and small bodies (`<= kMaxInlineDataFrameCopySize`) copied into `HttpResponse` are copied a second time into `_outputBuffer` before freeing `HttpResponse`.
- **HTTP/1.1 client request header scans, `no-reuse` / cookie head splicing, and convenience-verb scratch**: `Http11RequestWriter::write()` calls `req.hasHeader(http::Connection)` and (when `bodyLength() != 0`) `req.expectsContinue()` (`HeadersLinearSearch()` across all request headers, repeated in `performExchange()` when a sink is active): track `Connection` and `Expect` presence bits in `HttpMessage::Options` (like `hasContentEncoding()`). When `!config.keepAlive` (`no-reuse`) or cookies are present, `SpliceRequestHeadLines()` copies the entire `wire` buffer including any inline body into `_reqBodyScratch` to insert `\r\nconnection: close` or `Cookie:`, even though `writeAll(head, body)` already accepts two buffers: pre-emit `connection: close` in `HttpRequest::initHead()` when HTTP/1.1-only, and splice only the head while scatter-writing an inline body (when no captured body is present). Convenience verbs (`get()`, `head()`, `post()`, `put()`, `del()`) also allocate and free a temporary `HttpRequest` per call (`HttpRequest::initHead()` computes `res.host.contains(':')` and `ndigits(res.port)` 4 times each); evaluate reusing a scratch `HttpRequest` buffer for these verbs.
- **HTTP/1.1 client decompression scratch reuse and incremental decoding**: on single-coding responses (`gzip`, `br`, `zstd`), `HttpCodec::DecompressFullBody()` enters `DualBufferDecodeLoop()` with `dst = &tmpBuffer` (`_codec.decompressTmp`) and swaps into `outBuffer` (`_codec.decompressOut`) at the end. After Request 1, `InstallBodyStorage()` places a warm `replacement` into `decompressOut` while `decompressTmp` stays at capacity 0 - forcing Request 2 to cold-grow `decompressTmp` from 0 bytes and pinning 2x decoded-body scratch memory (`decompressOut` + `decompressTmp`) permanently even without stacked encodings (also affecting HTTP/2). Start `dst = &outBuffer` whenever `src` does not alias `outBuffer` (always true in `DecompressFullBody()`). For buffered single-coding compressed HTTP/1.1 responses (`Content-Length` and chunked), also benchmark decoding each read / chunk directly into `_codec.decompressOut` as it arrives (reusing `ResponseStreamer`'s streaming decoder path), removing the `_bodyBuf` staging copy on chunked compressed responses and overlapping decompression with network reads.
- **HTTP/2 client request HPACK pseudo-header fast paths and `:authority` cache**: `Http2Connection::sendRequestHeaders()` calls `_hpackEncoder.encode()` 4 times for `:method`, `:scheme`, `:authority`, and `:path` on every request (plus `req.hostHeaderValue()`'s `HeadersLinearSearch()` and `name != http::Host` per header in `HeadersView`), and checks `hasPendingTableSizeUpdate()` on every field. Emit fixed 1-byte static codes directly for `:method` (`GET` = `0x82`, `POST` = `0x83`), `:scheme` (`http` = `0x86`, `https` = `0x87`), and `:path` (`/` = `0x84`, `/index.html` = `0x85`, or static name index `0x04` + `EncodeString()` when `!indexRequestPath`), cache `:authority`'s dynamic-table serial per pooled connection (invariant across requests to the same `originKey()`), check pending table-size updates once per header block, and honor `Http2Config::sendContentLengthHeader` on outgoing client requests.
- **HTTP/2 client single-stream lookup cache and `_closedStreamsFifo` fixed ring**: while `HttpClient` drives one stream at a time, every exchange probes `Http2Connection::_streams` (`FlatHashMap`) repeatedly for the same `streamId` (`prepareSendHeaders()`, `handleHeadersFrame()`, every `handleDataFrame()`, back-to-back `sendWindow()` + `prepareSendData()` per upload chunk, and `sendWindowUpdate()`). After stream 16 on a pooled connection, `pruneClosedStreams()` also runs `_closedStreamsFifo.erase(begin(), begin() + 1)` - a 64-byte `std::memmove` on a heap-allocated `vector<uint32_t>` on every single request. Cache the last-accessed `(streamId, Http2Stream*)` (or fast-path a single active stream) and replace `_closedStreamsFifo` with an inline 16-entry circular array (also benefiting server connections).
- **HTTP/2 client incremental decompression from `_inBuf`**: for non-sink compressed responses (`Content-Encoding` with a single coding such as `gzip`, `br`, or `zstd`), `exchangeForHttp2()` copies every compressed `DATA` frame into `_bodyBuf` first and runs `HttpCodec::DecompressFullBody()` only after `END_STREAM`. Benchmark decoding each `DATA` frame directly from `_inBuf` into `decompressOut` as it arrives (reusing `ResponseStreamer`'s streaming decoder path), removing the `_bodyBuf` staging copy and overlapping decompression with frame arrival.
- **Header lookup and mutation**: `HttpMessage` rescans its flat buffer. Profile 4 to 32 headers before considering an index (no allocation, no growth of the common case).
- **`Content-Length` getting shorter** moves the body (`bodyInlineSet()`, `bodyInlineAppend()`, direct compression). Measure how often, then consider leading zeroes or trailing spaces.
- **JWT / JWKS**: linear `Jwks::find()` and branchy base64url decoding. Benchmark by algorithm, token size and key count, including failure paths.
- **Hot object layout**: `sizeof` and cache-line profile of `ConnectionState`, `Http2Stream`, `WebSocketHandler`, `HttpMessage`, `HttpRequestView` and client connection state at 10k objects.
- **zlib streaming** (not zlib-ng): each streamed response recreates the deflate state (4 allocations of 64 to 128 KiB).
- **Missing benchmark**: fragmented and compressed WebSocket messages, end to end.
- **Tracing**: measure the HTTP/2 and middleware spans in [tracing-span_bench.cpp](../benchmarks/internal/tracing-span_bench.cpp). Baseline of the HTTP/1.1 request span: about 90 ns and no allocation on the event loop, against 1.65 µs and 35 allocations through the opentelemetry-cpp SDK.

#### Network and platform

- **HTTP/1.1 accept path and connection churn**: `SingleHttpServer::acceptNewConnections()` runs a speculative `handleReadableClient()` + `completeOutOfBatchRead()` after every `accept4()`. Without data already queued, this pays a `recv()` -> `EAGAIN` syscall and an unconditional `steady_clock::now()` + `refreshKeepAliveDeadline()` in `restartKeepAliveIdleWindow()` even when 0 bytes were read. Skip the post-accept idle-window clock read when nothing was read; evaluate opt-in Linux `TCP_DEFER_ACCEPT` (weighing interaction with `headerReadTimeout` for silent clients) and deferring `epoll_ctl(ADD)` until after the initial read so single-request `Connection: close` connections skip `epoll_ctl(ADD)` + `epoll_ctl(DEL)`.
- **HTTP/2 `sendfile()` and `MSG_ZEROCOPY` for h2c / kTLS**: `Http2ProtocolHandler::sendPendingFileBody()` always uses `pread()` + `sendmsg()` (2 copies), and `ConnectionIo::flushOutbound()` never uses `MSG_ZEROCOPY` for HTTP/2 `OutputBlock`s even on plain sockets (`h2c`). Benchmark `send()` frame header + `sendfile()` on h2c / kTLS (especially when `peerSettings.maxFrameSize` >= 64 KiB, where syscall overhead is amortized) and retaining completed `OutputBlock::_owner` buffers in `zerocopyBuffers` for large h2c bodies.
- **HTTP/2 handler recycling on connection churn**: `ConnectionState::reset()` destroys `protocolHandler` (`Http2ProtocolHandler`, `Http2Connection`, HPACK tables, stream maps, `_outputBuffer`), so each new HTTP/2 connection reallocates them from scratch. Measure under high HTTP/2 connection churn before adding a bounded freelist.
- **HTTP/1.1 client idle-reuse vetting syscall (`IsConnectionStale`)**: `acquireConnection()` calls `IsConnectionStale(fd)` (`::recv(MSG_PEEK | MSG_DONTWAIT)`) on every pooled HTTP/1.1 request - even microseconds after the previous exchange - although `performExchange()` already retries transparently on `closedUnanswered && http::IsIdempotent(req.method())`. Benchmark gating the pre-send `MSG_PEEK` on idle age for idempotent requests (cutting 1 of the 4 syscalls on a keep-alive HTTP/1.1 GET).
- **HTTP/1.1 client connection churn (`no-reuse`): numeric-IP connect fast path and per-connection `epoll_ctl`**: every `no-reuse` request runs `ConnectTCP()` -> `::getaddrinfo()` + `::freeaddrinfo()` even for numeric IP literals (`127.0.0.1` / `::1`, where `ParseAddress()` already fills a stack `sockaddr_storage` with no allocation), then `armLoop()` -> `epoll_ctl(ADD)` + `epoll_wait()`, then `dropConnection()` -> `unregisterIfCurrent()` -> `epoll_ctl(DEL)` right before `close(fd)`. Add a `ParseAddress()` fast path in `ConnectTCP()` for numeric hosts, and benchmark waiting with `::poll(&pfd, 1, remainingMs)` directly on non-keep-alive connections (or skipping `epoll_ctl(DEL)` before `close()` on Linux) to cut 1 to 2 syscalls per `no-reuse` request.
- **HTTPS client TLS read-ahead and Linux `SigpipeBlocker` syscalls**: `HttpClientTlsContext` does not enable `SSL_CTX_set_read_ahead(pSSL, 1)` (unlike the server's `TlsContext`), leaving `TlsTransport::_readUntilDrained` false so OpenSSL issues 2 `read()` syscalls per TLS record (5-byte header + body: 2 reads per small HTTPS response, 128 reads for a 1 MiB download) and decrypts only one record per `read()` call. Evaluate enabling read-ahead on client contexts while ensuring buffered non-application records (such as TLS 1.3 `NewSessionTicket`) do not cause `transport.hasPendingReadData()` (`SSL_has_pending()`) to clear `_keepAlive` in `exchangeForHttp11()`. On Linux, `performExchange()` also constructs `SigpipeBlocker(req.isTlsRequest() || req.hasBodyFile())` on every HTTPS exchange and file upload (`pthread_sigmask(SIG_BLOCK)` + `sigtimedwait()` + `pthread_sigmask(SIG_UNBLOCK)` = 3 extra syscalls per request even on success): benchmark a thin Linux OpenSSL socket `BIO` using `send(..., MSG_NOSIGNAL)` for HTTPS (0 syscalls) and gating `sigtimedwait()` on write errors for `sendfile()`.
- **HTTP/2 client connection churn (`no-reuse`): skip closing flush and recycle `Http2ClientEngine`**: at the end of `ClientConnection::exchangeForHttp2()`, `if (conn.hasPendingOutput())` calls `engine.flushOutput()` even when `!config.keepAlive`, `!engine.reusable()`, or `streamRefused` - paying an extra `send()` / `SSL_write_ex()` syscall and TLS record to emit a `SETTINGS ACK` or trailing `WINDOW_UPDATE` right before `dropConnection()` closes the socket. Every fresh HTTP/2 connection also allocates a new `std::unique_ptr<Http2ClientEngine>` (`Http2Connection`, 16+ KiB `_inBuf`, `_outputBuffer`, `_streams`, `_closedStreamsFifo`, HPACK tables, and 512 B `DecodedHeaders::storage`) and frees all of them on close. Skip the trailing housekeeping flush when the connection will not be kept alive, and benchmark keeping one recycled `Http2ClientEngine` on `HttpClient` (resetting protocol state while preserving buffer and map capacities).
- **HTTP/2 client idle-reuse vetting syscalls (`prepareForReuse`)**: `Http2ClientEngine::prepareForReuse()` runs `IsConnectionStale(fd)` (`recv(MSG_PEEK | MSG_DONTWAIT)`) on every pooled HTTP/2 request - even microseconds after the previous exchange - and after draining idle control frames (such as the server's `SETTINGS ACK` arriving after Request 1) runs a second trailing `IsConnectionStale(fd)` after `ReadAppend()` returned `ReadReady` (`EAGAIN`). Skip the trailing `MSG_PEEK` on `PlainTransport` (where `ReadReady` already proves `EAGAIN`, unlike `TlsTransport`'s unclean-EOF mapping), and benchmark gating the pre-send `MSG_PEEK` on idle age for idempotent requests (which `performExchange()` already retries transparently on an unanswered close).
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
