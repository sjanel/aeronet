# Performance and tuning

aeronet is designed to serve requests with few system calls, few allocations, and no copies of request or response data. The defaults suit most deployments; this page explains what the server does on the hot path and which settings change its trade-offs.

## How a request is served

- **One event loop per thread, nothing shared.** Each worker of a `MultiHttpServer` has its own listening socket (`SO_REUSEPORT`), event loop, connections, and copy of the router: no lock on the request path. See [Servers and lifecycle](../guides/server-lifecycle.md#threading-model).
- **Parsing without copies.** The request is parsed in place in the connection buffer: path, headers, parameters, and body are views into it (see [Requests](../guides/requests.md#lifetime-of-request-data)). Duplicate headers are merged in place, without allocation.
- **One read per request.** The edge-triggered read loop stops on a short read, which proves the kernel queue empty, instead of reading again until `EAGAIN`. Over TLS too: the transport stops decrypting once a socket read of OpenSSL returned less than it asked for (see [TLS record I/O](../protocols/tls.md#tls-record-io)). Plaintext sockets use `recv()` / `send()` / `sendmsg()`, which skip the file layer checks of `read()` / `write()`, and the records of user-space TLS are written by `send()` on Linux.
- **A request sent with its connection is served right after the accept**, before the registration of the connection in the event loop: a connection closed by its first request (`Connection: close`) is never registered, which takes about 7% less server CPU (cleartext, loopback). Tests: [http-errors_test.cpp](../../tests/http-errors_test.cpp) (`ConnectionManagerErrors.ConnectionClosedByTheRequestSentWithItIsNotRegistered`, `ConnectionManagerErrors.RegistrationFailureAfterTheFirstResponseClosesTheConnection`), [http-backpressure_test.cpp](../../tests/http-backpressure_test.cpp) (`HttpBackpressure.ResponseBlockedBeforeTheRegistrationOfTheConnection`).
- **Pipelined requests served in place, answered by a single write.** The HTTP/1.1 requests pipelined in a read are served where they are in the input buffer, then erased at once: the rest of the buffer moves once per read, rather than once per served request. Their responses are written together, in a single gather write once the requests of the read are served, rather than each by its own write: a syscall per response is saved, and, with Nagle's algorithm (`tcpNoDelay` set to `Disabled`), the responses no longer wait for the client to acknowledge the first one (40 ms with delayed acknowledgments). A batch is written as soon as it reaches 64 KiB, or with a response carrying a file; the response to the last request of the read is written right away, so that a connection receiving one request at a time writes each response immediately. Tests: [http-additional_test.cpp](../../tests/http-additional_test.cpp) (`HttpPipeline.*`). Benchmark: [http1-pipeline_bench.cpp](../../benchmarks/internal/http1-pipeline_bench.cpp).
- **One buffer per response.** Status line, headers, and an inline body are laid out in a single buffer, as they are sent; a large owned body is sent from its own buffer. Head and body go out in a single gather write (`writev`, `WSASend` on Windows).
- **No copy of waiting output.** When a client reads slowly, the HTTP/1.1 responses and streamed chunks produced while earlier output waits for the socket are queued behind it in their own buffers: neither they nor the waiting output are copied (small ones, up to 4 KiB together, are merged), and they go out several at a time, in a single gather write. While the socket is full, the small ones wait for its writable event rather than retrying a write each.
- **Few segments.** On Linux, a flush taking several writes does not split its output in partial segments. On a plaintext socket, the head of a response followed by its file is written with `MSG_MORE`, which costs no system call: the end of the head leaves with the start of the file. The other ones are done under `TCP_CORK`: output queued around a file, user-space TLS output longer than one record (OpenSSL writes each record on its own; corking takes 10 to 18% less CPU per response from 32 KiB to 1 MiB), and files over TLS. A flush made of a single write - most responses, and kTLS output, whose records the kernel builds - is not corked, which would only cost two `setsockopt()` calls. Tests: [connection-state_test.cpp](../../aeronet/server/test/connection-state_test.cpp) (`ConnectionStateCorkTest.*`), [transport_test.cpp](../../aeronet/sys/test/transport_test.cpp) (`PlainTransport.WriteBeforeMoreIsHeldUntilTheNextWrite`), [http-core_test.cpp](../../tests/http-core_test.cpp) (`HttpSmallFile.HeadOfAnEmptyFileIsNotHeld`).
- **Large files leave room for the other connections.** Even if its client reads faster than the server sends, a connection only sends 1 MiB of a file (half of `maxOutboundBufferBytes` for the files of its HTTP/2 streams) before the other ready connections are served. On Linux, the bytes that are not in the page cache are loaded from the disk by [background threads](#files-read-from-the-disk).
- **Reuse.** Closed connection objects are kept for reuse (`maxCachedConnections`) with their buffers (halved above 64 KiB), and output buffers keep their capacity across the requests of a connection.
- **One hot input buffer per event loop.** A connection without pending input (HTTP/1.1, HTTP/2 or WebSocket) reads into the input buffer of the previous such read of its event loop, still in the CPU caches, instead of its own, and gives it back once its input is served: an idle keep-alive connection holds no input buffer. A connection only keeps one while it holds a partial request or frame. A large WebSocket payload sent back from `onMessage` is written from that buffer, without copy, and the `permessage-deflate` streams of the connections negotiated without context takeover are shared by the event loop (see [WebSocket](../protocols/websocket.md#compression-permessage-deflate)).
- **No request kept by idle connections.** The request object and its header map (about 1.3 KB for the headers of a browser) are also lent by the event loop, to the connections and to the HTTP/2 streams that have a pending request only. An idle cleartext connection takes about 0.8 KB of heap memory over HTTP/1.1, 1.2 KB for a WebSocket and 3.5 KB over HTTP/2, besides the memory of its socket in the kernel. With 10,000 connections taking turns, this takes about 5% less server CPU per request over HTTP/1.1, and 4% over HTTP/2, than a request per connection. Tests: [connection-loopback_test.cpp](../../aeronet/server/test/connection-loopback_test.cpp) (`ConnectionLoopbackTest.RequestIsLentUntilItIsServed`, `ConnectionLoopbackTest.RequestIsKeptByItsAsyncHandler`).
- **No large buffer kept by idle or closed connections.** Once its input is served, a connection halves its body buffer if larger than 64 KiB (the decoded chunks of a chunked upload, or a decompressed body), and keeps a smaller one as is for its next requests: an idle connection does not keep the size of its largest upload. A closed connection releases what it used at its close, not when its object is reused by another connection (up to an hour later): the file it was sending (a deleted file would keep its disk space, and its descriptor would count against `RLIMIT_NOFILE`), its TLS session, its protocol handler; and its buffers larger than 64 KiB are halved. Tests: [http-core_test.cpp](../../tests/http-core_test.cpp) (`HttpChunkedUpload.*`, `HttpLargeFile.ClosedConnectionDoesNotKeepItsFileOpen`), [connection-storage_test.cpp](../../aeronet/server/test/connection-storage_test.cpp) (`CachedStateReleasesWhatItsConnectionUsed`), [connection-state_test.cpp](../../aeronet/server/test/connection-state_test.cpp) (`ResetHalvesOnlyTheLargeBuffers`).
- **Idle TLS connections without OpenSSL buffers.** After `idleBufferReleaseDelay` (1 s) without activity, a TLS connection frees the read and write buffers of OpenSSL, about 17 KB each, allocated again for its next request (see [Memory of idle connections](../protocols/tls.md#memory-of-idle-connections)).
- **Cheap timers.** Keep-alive deadlines and the timers of HTTP/2 connections live in a min-heap updated once per `keepAliveTimeout` (or TLS `idleBufferReleaseDelay`) for an active connection, not once per event; timeouts are driven by a timer, independently of traffic.

Large payloads avoid user-space copies: files larger than `inlineFileThresholdBytes` are sent with `sendfile()`, large buffers with [`MSG_ZEROCOPY`](#msg_zerocopy) on Linux, and files over TLS with `sendfile()` too when [kernel TLS](../protocols/tls.md#kernel-tls-ktls) is enabled (off by default). Over HTTP/2, `sendfile()` is only used for the clients accepting [large DATA frames](../protocols/http2.md#flow-control-and-memory). Responses can be [compressed while they are written](../guides/compression.md#direct-compression).

On Windows, the files are read then sent by blocks of 256 KiB: `TransmitFile` waits for the client to read, which would block the event loop. The kernel is given at most 256 KiB per write too, as it takes a whole write, whatever its size, while the send buffer of the socket is not full: of a body of 64 MiB that the client does not read, it holds 1 to 3 MiB (depending on the receive buffer of the client) instead of all of it. Neither is slower: over loopback, 40% more throughput than `TransmitFile` for a file, and as much as with larger writes for a body in memory. Tests: [file-sendfile_test.cpp](../../aeronet/sys/test/file-sendfile_test.cpp) (`PlainTransportLoopback.*`), [http-core_test.cpp](../../tests/http-core_test.cpp) (`HttpStreaming.ClientNotReadingItsFileDoesNotBlockTheOthers`).

Tests: [http-core_test.cpp](../../tests/http-core_test.cpp) (`DeferredReadDoesNotWaitForThePollTimeout`, `PartialRequestsKeepTheirInputWhileOtherConnectionsAreServed`), [event-loop_test.cpp](../../aeronet/sys/test/event-loop_test.cpp) (polls without waiting).

## Settings

| Setting | Default | Trade-off |
| --- | --- | --- |
| `nbThreads` | hardware threads | Event loops of a `MultiHttpServer`. More threads than cores rarely helps; fewer leave room for other processes or `deferWork()` threads. |
| `maxPerEventReadBytes` | 128 KiB | Fairness budget of a connection per readable event, reads and writes included. Beyond it, other ready connections are served first, then the rest of its input at the end of the loop iteration (the next poll does not wait while such input is left). Raise it for few connections with large bodies, lower it for many concurrent clients. A large budget takes several reads, so it does not enlarge the input buffers. |
| `minReadChunkBytes` | 4 KiB | Initial and smallest read size of a connection. The read size doubles after each read filling it, up to 256 KiB (`HttpServerConfig::kMaxReadChunkBytes`), and halves after a read filling less than a quarter of it: small requests are read in small reads, into little memory, while uploads are read in large reads. |
| `maxAcceptBatchSize` | 64 | Connections accepted per loop iteration, so that bursts do not starve open connections. `std::numeric_limits<uint32_t>::max()` for no limit. |
| `pollInterval`, `pollIntervalMinFactor`, `pollIntervalMaxFactor` | 500 ms, 1.0, 1.0 | Longest sleep of an idle loop: bounds how fast `stop()` and predicates are noticed. Timeouts do not depend on it, except on Windows, where the ones shorter than it are checked at this interval. Factors let saturated loops poll faster and idle loops back off. |
| `tcpNoDelay` | `Auto` | `Auto` and `Enabled` set `TCP_NODELAY` on all the connections. With Nagle's algorithm (`Disabled`), the end of an output of several writes waits for the client to acknowledge its previous partial segment, up to 40 ms with delayed acknowledgments: the second chunk of a streamed response (41 ms per response of 4 small chunks, instead of 0.1 ms), the end of a file larger than `inlineFileThresholdBytes` (0.3 to 4% of the 64 KiB ones on loopback, depending on the size of their head), the last TLS record of a response, or an HTTP/2 response behind `WINDOW_UPDATE` frames. In exchange, a handler streaming many tiny chunks sends fewer packets: 50 chunks of 100 bytes take a third of the CPU. On Linux, the option is set once on the listening socket, whose accepted connections inherit it, rather than with a `setsockopt()` per connection; a configuration update applies to the connections accepted after it. Tests: `HttpTcpNoDelay.StreamedChunksDoNotWaitForAcknowledgments` in [http-core_test.cpp](../../tests/http-core_test.cpp), `SocketOpsTest.AcceptedSocketsInheritTcpNoDelayOfTheListener` in [socket-ops_test.cpp](../../aeronet/sys/test/socket-ops_test.cpp), `ConnectionManager.AcceptedSocketsGetTcpNoDelayFromTheListener` and `ConnectionManager.TlsConnectionsGetTcpNoDelayUnderAuto` in [http-errors_test.cpp](../../tests/http-errors_test.cpp). |
| `zerocopyMode`, `zerocopyMinBytes` | `Opportunistic`, 128 KiB | [`MSG_ZEROCOPY`](#msg_zerocopy) for the response writes of at least `zerocopyMinBytes` of plaintext HTTP/1.1 connections, and the response bodies of at least this size of plaintext HTTP/2 ones. Below about 10 KiB, pinning pages costs more than copying. |
| `maxZerocopyPendingBytes` | 8 MiB | Response bytes a connection may retain until the completion of their zerocopy sends; beyond it, its writes are copied until completions release some. Keep it above the largest socket send buffer (4 MiB by default on Linux, `net.ipv4.tcp_wmem`): with 4 MiB, a client downloading 32 bodies of 1 MiB at once over HTTP/2 gets most of them copied. |
| `maxOutboundBufferBytes` | 4 MiB | Response data queued for a connection that reads slowly. Beyond it, an HTTP/1.1 connection is closed once flushed, and HTTP/2 stops reading frames. The output batched for pipelined HTTP/1.1 requests is written first: a larger response written at once, alone or behind them, keeps its connection (test: `LargeResponseBehindBatchedOnesKeepsItsConnection` in [http-backpressure_test.cpp](../../tests/http-backpressure_test.cpp)). |
| `maxCachedConnections` | 10 | Closed connection objects kept for reuse, with their buffers (halved above 64 KiB). |
| `minCapturedBodySize` | 1 KiB | Owned response bodies smaller than this are copied next to the head. |
| `inlineFileThresholdBytes` | 16 KiB | An HTTP/1.x response with a file of at most this size reads it into the buffer of its head, written with it at once, instead of sending it after its head with `sendfile()`. Reading costs a copy of the file, `sendfile()` more system calls: on loopback, an event loop saturated by 32 connections takes 9% less CPU per request by reading files of 8 KiB, 6% less at 16 KiB, as much from 24 to 32 KiB, and 18% more at 64 KiB. `0` always uses `sendfile()`. TLS without [kTLS](../protocols/tls.md#kernel-tls-ktls) copies the files anyway: those of at most 64 KiB are then read with their head even under a lower threshold, except `0`. A file whose bytes would take the output of the connection over `maxOutboundBufferBytes` is not read: a connection closes when output over that limit waits for its socket. HTTP/2 always reads files, to frame them. Tests: `HttpSmallFile` in [http-core_test.cpp](../../tests/http-core_test.cpp), `HttpResponseDispatchErrors.SmallFileTakingTheOutputOverItsLimitIsNotRead` and `HttpFileLoad.UserSpaceTlsReadsTheSmallFilesWithTheirHead` in [http-errors_test.cpp](../../tests/http-errors_test.cpp), `HttpResponseDataTest.InlineFilePayload*` in [http-message-data_test.cpp](../../aeronet/objects/test/http-message-data_test.cpp); benchmark: `file-response_bench`. |
| `maxFileLoadThreads` | 4 | Background threads of each event loop [loading files from the disk](#files-read-from-the-disk). `0` reads them on the event loop. |

On Linux, a write to a connection reset by the peer fails with `EPIPE` instead of raising `SIGPIPE`, whose default action kills the process: writes use `MSG_NOSIGNAL`, over user-space TLS too, and event-loop threads block `SIGPIPE` while they run, for those that cannot pass a flag (`sendfile()`, OpenSSL with kTLS). The process-wide `SIGPIPE` disposition is left untouched; threads created from an event-loop thread inherit the blocked signal.

A signal handler installed without `SA_RESTART` may interrupt (`EINTR`) the `sendfile()` of a file response, or the `pread()` of one sent through user-space TLS, whose read of the file can block (on a network file system for instance): the call is retried right away, as the socket writes are. Tests: `ConnectionStateSendfileTest.*EintrIsRetried` in [connection-state_test.cpp](../../aeronet/server/test/connection-state_test.cpp), `HttpResponseDispatchErrors.SendfileInterruptedIsRetried` in [http-errors_test.cpp](../../tests/http-errors_test.cpp).

## MSG_ZEROCOPY

On Linux, the large response writes of plaintext connections (HTTP/1.1, and [HTTP/2](#http2-bodies) with prior knowledge) use `MSG_ZEROCOPY`, from `zerocopyMinBytes`: the kernel sends the bytes from the response buffer instead of copying them into the socket buffer, saving CPU and memory bandwidth on large responses. The listening socket enables it (`SO_ZEROCOPY`, inherited by the accepted sockets) when the kernel supports it (4.14 and later); otherwise, and with `zerocopyMode` `Disabled`, responses are copied as usual.

The kernel reads the bytes after the write returned, until it reports the completion of the send, once the peer acknowledged them. Until then, the server keeps the buffer alive and unchanged:

- Completions arrive in the socket error queue, which the event loop reads when the socket reports `EPOLLERR`, releasing each buffer as soon as its sends completed. A static body ([`bodyStatic()`](../guides/responses.md#bodies)) must stay unchanged until then too.
- A connection retains at most `maxZerocopyPendingBytes` of response bytes, each retained buffer counting for at least `zerocopyMinBytes` (a single larger write may use zerocopy while less than that is retained): beyond it, its writes are copied until completions release retained buffers.
- Output produced while a response waits for a slow reader is queued in its own buffers, never appended to the one the kernel still reads: neither is copied, and the queued buffers are sent with `MSG_ZEROCOPY` too, several per send.
- A graceful close (`Connection: close`, peer EOF, drain) waits for the completion of the sends. An idle keep-alive connection whose sends are still in flight at `keepAliveTimeout` is closed once they complete, as the kernel would finish sending copied data after a close.
- The sends in flight must progress: a connection whose client acknowledges nothing during a whole `keepAliveTimeout`, or during `Http2Config::streamIdleTimeout` if it is longer while HTTP/2 requests are in progress (running handlers and CONNECT tunnels included), is reset, with or without keep-alive. What the client sends meanwhile does not count: it could otherwise keep the response buffers and their locked memory without ever reading. An HTTP/2 client that sends nothing either is usually closed before, for not answering the PING frames of the server (`pingInterval`, `pingTimeout`).
- A connection forcibly closed with sends in flight (server stop, drain deadline, timeouts) is reset too: the kernel then drops its send queue, and the server keeps its buffers one more second, for the packets already handed to the network device.

`Opportunistic` mode (the default) skips loopback peers, and stops using `MSG_ZEROCOPY` on a connection once the kernel reports that it copied the data anyway: a peer of the same host, through a container network for instance, or a network device without scatter-gather. `Enabled` uses it for every connection, which is only useful to test it locally: the kernel always copies the data sent to a local socket, so measuring the gains needs the client on another host, as the [LAN tests](../development/testing.md#lan-tests) have it.

`MSG_ZEROCOPY` is not used for TLS (kTLS sockets reject it, and user-space TLS copies the data while encrypting it), WebSocket and CONNECT tunnels (their output buffers are reused once written, and a tunnel may wait for its client without limit), the data that a [streaming handler](../guides/streaming-responses.md) writes (its buffer is only read during the call; what waits for the socket is copied, then may use it), nor for files, which `sendfile()` already sends without copy.

### HTTP/2 bodies

Over cleartext HTTP/2, the response bodies of at least `zerocopyMinBytes` are sent from their memory, whatever the size of their DATA frames, and so are the chunks of at least this size of the files that [`sendfile()`](../protocols/http2.md#flow-control-and-memory) does not send. The bodies of 4 KiB or more around a large one are sent from their memory with it, and the frame headers, with up to 2 KiB of smaller responses and control frames, are copied beside them, so that a write covers up to 2 MiB of output. More output than that before a large body (over 1 KiB to copy, or 128 KiB in all) is copied and written first. Without a large body, all of them are copied: multiplexed ones of 8 to 16 KiB take 6 to 12% more CPU with `MSG_ZEROCOPY`.

- A body larger than the flow-control credit of its stream is copied, except its last part: the stream keeps its memory until then, and may free it if it is reset.
- While the socket is full and zerocopy sends are in flight, a connection only writes once the socket is writable again, or before refusing a request for lack of room in its output, not each time it reads frames of its client: each send costs a notification, whatever its size.

CPU cycles of the event loop per MiB, compared with copied responses, on a link of 25 Gb/s simulated with a `dummy` network interface (no driver nor IOMMU cost, 100 µs of round trip), by maximum frame size of the client. These figures are for a single connection, and need enough [locked memory](#locked-memory) for several ones:

| Responses | 16 KiB frames (default) | 1 MiB frames (Go) |
| --- | --- | --- |
| Bodies of 128 KiB, one at a time | -5 to -15% | -20% |
| Bodies of 1 MiB, one at a time | -31% | -42% |
| Bodies of 1 MiB, 32 at a time | -34% | -54% |
| Files of 1 MiB, one at a time | -21% | `sendfile()` |
| Bodies of 16 KiB and 1 MiB alternately, 20 at a time | -34% | -51% |
| Bodies of 16 KiB and 128 KiB alternately, 20 at a time | 0% | -29% |

Between two hosts over Wi-Fi, bodies of 1 MiB with the default frames take 23% less CPU.

### Locked memory

Each zerocopy send pins its pages, which counts against the locked memory limit of the user (`RLIMIT_MEMLOCK`, unless the process has `CAP_IPC_LOCK`) and the option memory of the socket (`net.core.optmem_max`). When they are exhausted, the send fails with `ENOBUFS`: the server logs it once, and copies its responses until one of its sends completes, or for one second.

The kernel counts a send whole until its last byte is acknowledged, even if the socket only took a part of it. The server thus cuts its sends to the room of the socket, and to about 2 MiB: a connection uses the size of its send buffer (4 MiB at most by default), and about 2 MiB more. All the connections of the user share the limit, 8 MiB by default for systemd services (`DefaultLimitMEMLOCK`), often 64 KiB or 8 MiB in containers. With 8 MiB, a single connection saves as much CPU as without limit, but four HTTP/2 connections with full send buffers only save 6%. Raise it (`LimitMEMLOCK=` in a systemd unit, `docker run --ulimit memlock=...`) for servers sending many large responses at once.

Tests: [zerocopy_test.cpp](../../aeronet/sys/test/zerocopy_test.cpp) (sends, cut to the room of the socket, completions out of order, real loopback sends), [http2-connection_test.cpp](../../aeronet/http2/test/http2-connection_test.cpp) (`Http2ConnectionZerocopy.*`: what is read in place, and when its memory is given back), [connection-io_test.cpp](../../aeronet/server/test/connection-io_test.cpp) (`ConnectionIoZerocopyTest.*`, `ConnectionIoHttp2ZerocopyTest.*`: retention without allocation, resets, stalled clients, limits, exhausted locked memory), [tests/http2-core_test.cpp](../../tests/http2-core_test.cpp) (`Http2Zerocopy.*`: parallel and reset streams, responses of all sizes, keep-alive timeout), [connection-state_test.cpp](../../aeronet/server/test/connection-state_test.cpp) (buffer retention, output queued behind a zerocopy send), [output-queue_test.cpp](../../aeronet/server/test/output-queue_test.cpp) (queue of the waiting output), [tests/http-core_test.cpp](../../tests/http-core_test.cpp) (`ZerocopyMode.*`: slow and stalled readers, retention limit, `ENOBUFS`, local peers; `HttpBackpressure.*`: streamed and pipelined responses, files among them, to slow readers), [tests/lan/lan_test.cpp](../../tests/lan/lan_test.cpp) (sends to another host that the kernel does not copy, the bytes of pipelined responses, completions at the pace of the network: see [LAN tests](../development/testing.md#lan-tests)). Fuzz test: [zerocopy_fuzz.cpp](../../fuzz/server/zerocopy_fuzz.cpp). Benchmark: [zerocopy_bench.cpp](../../benchmarks/internal/zerocopy_bench.cpp) (large responses, and a response streamed to a slow reader).

## Files read from the disk

An event loop sending a file that the page cache does not hold would wait for the disk, and its other connections with it. On Linux, it first asks the kernel whether the next bytes are cached (`preadv2(RWF_NOWAIT)`). If not, one of `maxFileLoadThreads` background threads loads the next MiB of the file in the page cache, while the event loop serves its other connections. The other responses that need this part of the file wait for the same load. The file is then sent from the page cache as any other one, its following MiB being loaded meanwhile (not further, however slowly its client reads): over HTTP/1.1, with or without TLS, and over HTTP/2, where only the stream of the file waits. The time that the disk takes does not count in `keepAliveTimeout` nor in the `streamIdleTimeout` of HTTP/2. At most 256 loads wait for a thread of each event loop, which reads the files beyond itself.

Some file systems cannot tell whether the bytes are cached: overlayfs above all (the files of a container image, unlike those of its volumes), and some network ones. Windows cannot either, for any file. Each part of a file is then loaded in the background, cached or not, and sent without another load for the next 10 seconds.

Latency of small requests (8 connections saturating one event loop) while other clients download files evicted from the page cache (NVMe drive, loopback):

| Downloads | 99th percentile, read by the event loop | by the background threads |
| --- | --- | --- |
| none | 0.07 ms | 0.07 ms |
| 10 files of about 20 MB per second | 0.8 ms | 0.11 ms |
| 100 files of about 2.5 MB per second | 1.3 ms | 0.11 ms |
| 100 files of about 300 KB per second | 0.4 ms | 0.08 ms |
| 3 files of about 20 MB at once, over HTTP/2 | 5.4 ms | 0.23 ms |

In exchange, a download from the disk takes up to 0.5 ms more: 10% at most for a download alone from this drive, which reads 5 GB/s.

The small files, [read into their response](../guides/static-files.md#transfers), are loaded by the same threads. The request of a file of the static file handler then waits like the one of an [async handler](../guides/async-handlers.md), and is answered as if the file had been in the page cache, compression included. So are the ranges sent as `multipart/byteranges`, and the directory listings, always read by these threads, on every system (a `directoryIndexRenderer` is still called by the event loop). For a file that is not in its [header cache](../guides/static-files.md#caching-and-conditional-requests), the same goes for the directories and the inodes that its path needs, when the kernel does not have them in memory (`openat2(RESOLVE_CACHED)`, since Linux 5.12).

Latency of small requests (8 connections saturating one event loop) while other clients request files of 64 KiB evicted from the page cache, whose paths the kernel still knows, or directory listings, from the static file handler. The slower storage is emulated, each read from the disk taking 1 ms more, as on network block storage:

| Requests | 99th percentile, read by the event loop | by the background threads |
| --- | --- | --- |
| none | 0.07 ms | 0.07 ms |
| 1000 files per second, NVMe drive | 0.23 ms | 0.08 ms |
| 300 files per second, 1 ms more per read | 3.3 ms | 0.07 ms |
| 170 files per second from overlayfs, 1 ms more per read | 2.5 ms | 0.06 ms |
| 10 listings of 1,000 files per second | 3.1 ms | 0.05 ms |
| 10 listings of 5,000 files per second | 20.8 ms | 0.6 ms |

In exchange, a listing takes 4 to 8% longer. The files already in the page cache are served as fast from overlayfs as if the event loop read them all.

On Windows 10 (SATA SSD, 4 cores), with the same clients:

| Requests | 99th percentile, read by the event loop | by the background threads |
| --- | --- | --- |
| none | 0.4 ms | 0.4 ms |
| 5 files of 20 MB per second | 2.6 ms | 0.7 ms |
| 100 files of 300 KB per second | 1.7 ms | 0.5 ms |
| 300 files of 64 KiB per second, static file handler | 2.8 ms | 0.8 ms |
| 500 files of 4 KiB per second, static file handler | 1.9 ms | 0.9 ms |

In exchange, a download of 20 MB alone from this drive takes 15 to 20% longer, and the files already in the page cache are loaded again every 10 seconds. This is not measurable for a file requested often, but 5,000 files of 4 KiB requested in turn are served 4% slower by the static file handler, and 13% slower with `HttpResponse::file()`. If all your files stay in the page cache, set `maxFileLoadThreads` to `0`.

The event loop still waits for the disk:

- for the bytes of the files on macOS, and when `maxFileLoadThreads` is `0`;
- to open a file on a network file system that asks its server each time, and to open any file on Windows. The first opening of a new file took 3.8 ms there, against 0.04 ms for the next ones, most likely because the antivirus scans it;
- for the static file handler, when it is called by another handler rather than registered in the router, and without async handlers (`AERONET_ENABLE_ASYNC_HANDLERS`).

Tests: [http-errors_test.cpp](../../tests/http-errors_test.cpp) (`HttpFileLoad.*`, `HttpStaticFileLoad.*`, `HttpFileSend.LargeFileIsSentInSeveralFlushes`), [file-loader_test.cpp](../../aeronet/sys/test/file-loader_test.cpp), [recent-file-loads_test.cpp](../../aeronet/sys/test/recent-file-loads_test.cpp), [file_test.cpp](../../aeronet/sys/test/file_test.cpp) (`LoadState*`, `ReadLoadedAt*`, `Load*`, `TryOpen*`), on Windows [file-load_test.cpp](../../aeronet/sys/test/file-load_test.cpp) and `ConnectionLoopbackTest.FileIsLoadedOnceBeforeItIsSent`, on every system `HttpStreaming.FileOfSeveralRegionsIsSentInOrder` in [http-core_test.cpp](../../tests/http-core_test.cpp), and for HTTP/2 [http2-core_test.cpp](../../tests/http2-core_test.cpp) (`Http2FileLoad.*`) and [http2-protocol-handler-flow-control_test.cpp](../../aeronet/server/test/http2-protocol-handler-flow-control_test.cpp) (`FilesLoadedTogetherKeepTheOutputBounded`, `FileFrameOfUnknownStateIsLoadedOnce`, `Http2ProtocolHandlerFileLoad.*`). Read-ahead and timeouts: [connection-loopback_test.cpp](../../aeronet/server/test/connection-loopback_test.cpp) (`FileSendLoopbackTest.*`).

## Many idle connections on Windows

The cost of an event loop depends on the connections that are active, not on the idle ones, as with epoll and kqueue. Each socket has its own poll request in the kernel (`IOCTL_AFD_POLL`), completed in an I/O completion port. `WSAPoll()`, used before, scans all the sockets at each call.

Requests per second of one event loop, small keep-alive requests over loopback, clients on the same machine (Windows 10, 8 logical cores):

| Idle connections | Active connections | `WSAPoll()` | Completion port |
| ---------------- | ------------------ | ----------- | --------------- |
| 0 | 1 | 35,600 | 34,900 |
| 0 | 8 | 73,200 | 67,400 |
| 0 | 32 | 87,600 | 79,200 |
| 0 | 100 | 85,500 | 86,500 |
| 100 | 8 | 51,900 | 66,800 |
| 1000 | 1 | 1,900 | 35,200 |
| 1000 | 100 | 49,000 | 83,600 |
| 5000 | 8 | 820 | 66,100 |

A few connections that are all active are served up to 10% slower: a socket that is not ready costs a request to the kernel and its completion. The sockets that were just active are first polled together, by a single request, which avoids most of them under load.

Microsoft does not document this request, but the event loops of libuv (Node.js), mio (Rust) and wepoll (ZeroMQ) rely on it. It needs no configuration, and there is no fallback to `WSAPoll()`.

This poller is level-triggered: it reports at each poll the input that is not read. The input of a connection is thus not watched while the server does not read it, because its response waits for a slow client or for the disk, or because its async handler runs. A client sending another request or closing its connection meanwhile would otherwise take a whole core.

Urgent data (`MSG_OOB`) is ignored. `WSAPoll()` reported it as input that no read consumed, so that a single byte kept the event loop busy.

Tests: [event-loop-interest_test.cpp](../../aeronet/sys/test/event-loop-interest_test.cpp) (`ReportsTheReadyDescriptorsAmongMany`, `UnreadInputOfSeveralDescriptorsIsReportedAgain`, `UrgentDataIsNotReported`), [http-paused-input_test.cpp](../../tests/http-paused-input_test.cpp) for the connections that are not read. Benchmark: [event-loop-idle-connections_bench.cpp](../../benchmarks/internal/event-loop-idle-connections_bench.cpp).

## Writing fast handlers

- Build responses with `req.makeResponse()`, and fill them in order: status, headers, body, trailers (see [Responses](../guides/responses.md)).
- Move large bodies into responses (`body(std::move(buffer))`) instead of copying them, and serve files with `file()` or the [static file handler](../guides/static-files.md).
- Prefer `headerAddLine()` to `header()` when the header cannot be present yet.
- Never block the event loop: move blocking work to `deferWork()` in an [async handler](../guides/async-handlers.md#performance), whose measurements show the cost of each approach.
- Restrict compression to compressible content types (`contentTypeAllowList`), and pick codec levels that fit your CPU budget.

## Measuring

`server.stats()` returns per-server counters; these describe output backpressure and [`MSG_ZEROCOPY`](#msg_zerocopy):

| `ServerStats` field | Meaning |
| --- | --- |
| `totalBytesQueued` | Response bytes accepted for sending. |
| `totalBytesWrittenImmediate`, `totalBytesWrittenFlush` | Bytes written at once, and bytes written later when the socket became writable. |
| `deferredWriteEvents`, `flushCycles` | How often output had to wait for the socket. |
| `maxConnectionOutboundBuffer` | Largest output queue of a connection: compare it with `maxOutboundBufferBytes`. |
| `zerocopySends`, `zerocopyBytes` | `MSG_ZEROCOPY` sends, and the bytes they sent. |
| `zerocopyCompletedSends` | Zerocopy sends whose completion the kernel reported, copied or not: once it equals `zerocopySends`, no buffer is retained. |
| `zerocopyCopiedSends` | Zerocopy sends whose data the kernel copied anyway (local peer, device without scatter-gather). |
| `zerocopyNoBufferSpaceFallbacks` | Zerocopy sends that failed with `ENOBUFS` (locked or socket option memory exhausted), each followed by copies until another send completes, for one second at most. |
| `zerocopyRetainLimitFallbacks` | Writes copied because their connection already retained `maxZerocopyPendingBytes`. |
| `zerocopyResetConnections` | Connections reset with zerocopy sends in flight (stalled reader, forced close). |

`MultiHttpServer::stats()` returns the counters of each worker (`per`) and their sum (`total`). The [benchmarks page](../BENCHMARKS.md) describes the benchmark suites, how CI runs them, and how to profile the server.
