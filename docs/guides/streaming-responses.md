# Streaming responses

A streaming handler writes its response piece by piece through an `HttpResponseWriter`, instead of returning a complete `HttpResponse`. It suits bodies too large to build in memory, such as an export generated row by row, without knowing their size in advance.

```cpp
#include <string>

Router router;
router.setPath(http::Method::GET, "/export", [](const HttpRequestView&, HttpResponseWriter& writer) {
  writer.status(http::StatusCodeOK);
  writer.contentType("text/csv");
  for (int row = 0; row < 100000; ++row) {
    if (!writer.writeBody(std::to_string(row) + ",value\n")) {
      break;  // the connection is closing: stop producing
    }
  }
  writer.end();
});
```

## How it works

- Set the status, the reason, and the headers (`header()`, `headerAddLine()`, `contentType()`) before the first write: the headers are sent with the first body bytes. The [reserved headers](responses.md#reserved-headers) (`transfer-encoding`, `content-length`, `connection`...) throw `std::invalid_argument`: the writer frames the body itself.
- Without length, the body is sent with chunked transfer encoding over HTTP/1.1, and as DATA frames over HTTP/2. Call `contentLength(n)` before the first write when the exact size is known: the response is then sent with `Content-Length` and without chunk framing, and you must write exactly `n` bytes (RFC 9110 §8.6). `contentLength(0)` declares an empty body: `Content-Length: 0`, and no write. The writer enforces it: a write beyond `n` bytes sends the bytes still due only and returns `false`, and `end()` after fewer bytes sends nothing more. Both fail the writer (`failed()`): the server closes the HTTP/1.1 connection after the bytes sent, or resets the HTTP/2 stream, so that the client neither reads the extra bytes as the next response nor waits for the missing ones. When the server compresses the body, the length of what it sends is not known in advance: the response is chunked instead (see [Compression](compression.md#streaming-responses)).
- An HTTP/1.0 client does not understand chunked encoding (RFC 9112 §6.1): without length, its response has neither `Content-Length` nor `Transfer-Encoding`, and its body ends with the connection (RFC 9112 §6.3), which is closed after it even if the client asked to keep it alive: the head carries `Connection: close`. Its trailers are dropped. With `contentLength(n)` and a body that is not compressed, the connection persists as for buffered responses.
- `writeBody()` sends the data, or queues it when the socket cannot take it yet: over HTTP/1.1, only what the socket did not take is copied. Over HTTP/1.1, it does so even when requests are pipelined behind this one, whose responses are otherwise written together. Over HTTP/2, the data is written to the socket each time 64 KiB wait, and the rest once the handler returns: a small response is written at once, along with those of the other streams. It returns `false` when the connection is closing: an error occurred, or the queued data exceeded `HttpServerConfig::maxOutboundBufferBytes`. Over HTTP/2, exceeding it, or `Http2Config::maxStreamPendingBytes` with the data beyond the credit of the client, resets the stream only. Stop writing then.
- `end()` completes the response. The server calls it when the handler returns without calling it, and further calls are ignored.
- Over HTTP/1.x, the head carries `Connection: close` when the connection closes after the response, as for buffered responses: the client asked for it, keep-alive is disabled, the request is the last one allowed by `maxRequestsPerConnection`, or the server drains. A drain that begins once the head was sent closes the connection after the complete response, without announcing it.
- For a `HEAD` request, the headers are sent and the body is discarded, so the same handler serves both methods. Without `contentLength()`, or when the body of the `GET` response is compressed, the `HEAD` response has no `Content-Length`, as the length of the chunked `GET` response is not known (see [Compression](compression.md#head-requests)).
- For a `1xx`, `204`, `205` or `304` status, which carry no content, what the handler writes is discarded, and the headers are sent without `Content-Length` nor `Transfer-Encoding`, except for the `Content-Length: 0` of an HTTP/1.1 `205` (see [Statuses without content](responses.md#statuses-without-content)). The status that counts is the one sent, which the [response middleware](middleware.md#response-middleware) may have changed: it runs first.
- The body is compressed automatically, like buffered responses: the server buffers the first `minBytes` (or decides from the length given to `contentLength()`), then compresses each piece written. See [Compression](compression.md#streaming-responses).

!!! warning
    A streaming handler runs to completion on the event-loop thread, and `writeBody()` never waits for the client to read: data the client does not read yet accumulates in the connection's outbound queue. The handler therefore cannot wait between two writes without blocking the event loop, and memory is bounded by `maxOutboundBufferBytes` per connection. Over HTTP/2, the client also limits what it receives with its flow-control windows, and the credit that it grants while the handler runs is only read once it returns: a response longer than the credit left when the handler starts plus `maxStreamPendingBytes` (4 MiB by default) is reset, however fast the client reads. Raise `maxStreamPendingBytes` and `maxOutboundBufferBytes` for longer ones, or send a [file](#files), which has no such limit. Streams that must stay open while events happen (server-sent events, progress notifications) are not supported by streaming handlers yet; use [WebSocket](../protocols/websocket.md) for them.

## Files

`writer.file(File, contentType)` sends a file as the whole body, with `sendfile()` on plaintext connections, and sets `Content-Length`. Over HTTP/1.x, a file of at most `HttpServerConfig::inlineFileThresholdBytes` (64 KiB) is read and written with the head (see [Settings](../operations/performance.md#settings)); over HTTP/2, its first DATA frames are sent with the HEADERS. Call it instead of writing the body; it returns `false` if body data was already written. `writer.file(File, offset, length, contentType)` sends a slice of it (a `length` of 0 reads to the end of the file). No body data nor trailer can follow: `end()` completes the response. A `HEAD` request gets the headers with the `Content-Length` of the file, and an empty file or slice a `Content-Length: 0` (over HTTP/2, the HEADERS frame ends the stream). See [Static files](static-files.md) for a complete file server.

## Trailers

`trailerAddLine(name, value)`, called before `end()`, adds a trailer sent after the body, for values computed while writing it:

```cpp
#include <string>

Router router;
router.setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
  writer.status(http::StatusCodeOK);
  std::size_t total = 0;
  for (int part = 0; part < 3; ++part) {
    const std::string chunk = "part-" + std::to_string(part) + "\n";
    total += chunk.size();
    writer.writeBody(chunk);
  }
  writer.trailerAddLine("x-total-bytes", std::to_string(total));
  writer.end();
});
```

Trailers need chunked encoding: they are ignored, with a warning, when `contentLength()` was set, and dropped for an HTTP/1.0 client. Unlike buffered responses, a streaming response does not announce its trailer names in a `trailer` header, as the headers are sent before the trailers are known.

## Errors

An exception escaping a streaming handler (or thrown when the server ends the response after it, out of memory for instance) before anything was sent is answered with `500 Internal Server Error`, without body, like for other handlers (see [Errors](responses.md#errors)). The head is sent with the first body bytes, or with the first ones past the compression threshold.

Once the head was sent, the status cannot change anymore: when the handler throws, or the compression of the body fails, the server tells the client that the response is incomplete instead. Over HTTP/1.1, it closes the connection without completing the body (no final chunk, or fewer bytes than the `Content-Length`); over HTTP/2, it resets the stream with `INTERNAL_ERROR` (it closes the connection if the exception interrupted the encoding of a frame). An HTTP/1.0 client receiving a body delimited by the close of the connection cannot tell it apart from a complete one. To report a failure that the client can tell apart, write a trailer before calling `end()`. The [request metrics](../operations/observability.md#request-metrics-callback) record such a response as a `500`, whatever its head, and a complete one with the status of its head, which the response middleware may have changed (`writer.status()` returns it once the head is sent).

## Choosing a handler kind

| Need | Handler |
| --- | --- |
| A response computed quickly | [Synchronous](responses.md), returning `HttpResponse` |
| A large response produced in one go | Streaming, as on this page |
| A file | [Static file handler](static-files.md), or `HttpResponse::file()` |
| Waiting for a database or another service | [Async](async-handlers.md) |
| Messages pushed to the client over time | [WebSocket](../protocols/websocket.md) |

A path can mix streaming and buffered handlers for different methods, see [Dispatch precedence](routing.md#dispatch-precedence).

## Tests

- Chunked and fixed-length streaming, `HEAD`, trailers, and backpressure with slow readers (`HttpBackpressure` tests): [tests/http-core_test.cpp](../../tests/http-core_test.cpp) and [tests/http-backpressure_test.cpp](../../tests/http-backpressure_test.cpp).
- `Connection: close` announced for keep-alive disabled, the request limit and the client's close (`StreamingKeepAlive` tests): [tests/http-core_test.cpp](../../tests/http-core_test.cpp); for a drain beginning before or after the head: [tests/http-server-lifecycle_test.cpp](../../tests/http-server-lifecycle_test.cpp).
- Streaming handlers answering `204`, `205` or `304`, or whose response middleware changes their status to or from one of them (`HttpBodylessStatus` tests, `ProtocolParity.ResetContentDropsTheBody`, `ProtocolParity.StatusSetByResponseMiddlewareDecidesTheStreamedContent`): [tests/http-core_test.cpp](../../tests/http-core_test.cpp) and [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
- Streaming to an HTTP/1.0 client, close-delimited or with a `Content-Length` (`Http10` tests), and writes sent at once when a pipelined request or an empty line follows the request (`HttpPipeline.StreamedResponseIsNotHeldByTheInputBehindIt`): [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp).
- The same HTTP/1.1 output whatever the socket takes at each write, and a write that fails in the middle of a chunk (`Http1PipelineTest.StreamedResponse*`): [http1-pipeline_test.cpp](../../aeronet/server/test/http1-pipeline_test.cpp).
- Streaming over HTTP/2: [tests/http2-core_test.cpp](../../tests/http2-core_test.cpp), with responses longer than the output limits, written while their handler runs (`Http2Core.StreamedResponseLargerThanTheOutputLimitsIsWrittenWhileItsHandlerRuns`, `Http2Core.StreamedWriteLargerThanTheOutputLimitIsWrittenAsTheSocketTakesIt`, `Http2Core.StreamingHandlerIsToldThatItsClientLeft`), and a write above the credit of the client (`Http2ProtocolHandler.StreamingWriteKeepsOnlyWhatExceedsTheCredit` in [http2-protocol-handler-flow-control_test.cpp](../../aeronet/server/test/http2-protocol-handler-flow-control_test.cpp)). The responses of the other streams go on once the handler returned: `Http2ProtocolHandler.OutputWrittenByAStreamingHandlerResumesTheOtherStreamsAfterIt` in [http2-protocol-handler-streaming_test.cpp](../../aeronet/server/test/http2-protocol-handler-streaming_test.cpp).
- Streamed files: `HEAD`, empty file and empty slice, on a connection answering more requests than the HTTP/2 concurrency limit (`ProtocolParity.StreamedFileWithoutBytesCompletesTheResponse`, `Http2ProtocolHandler.StreamingHandlerFileWithoutBodyEndsTheStreamOnItsHeaders`), sent with the head (`HttpSmallFile.IsWrittenWithItsHead`, `Http2ProtocolHandler.StreamingHandlerFileIsSentWithItsHeaders`), and truncated once announced (`Http2ProtocolHandler.StreamingHandlerFileTruncatedAfterItsSizeWasReadResetsTheStream`): [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp), [tests/http-core_test.cpp](../../tests/http-core_test.cpp) and [http2-protocol-handler-streaming_test.cpp](../../aeronet/server/test/http2-protocol-handler-streaming_test.cpp).
- Handlers throwing before or after the head was sent, and compression failing after it: [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp) and [http2-protocol-handler-streaming_test.cpp](../../aeronet/server/test/http2-protocol-handler-streaming_test.cpp). The end of the response throwing (`Http1PipelineTest.StreamedResponseFailsIfItsEndThrows`, `Http1PipelineTest.StreamedResponseWhoseEndThrowsIsFollowedByNoOther`, `Http2ProtocolHandler.StreamingResponseEndThrowing*`): [http1-pipeline_test.cpp](../../aeronet/server/test/http1-pipeline_test.cpp) and [http2-protocol-handler-streaming_test.cpp](../../aeronet/server/test/http2-protocol-handler-streaming_test.cpp).
- The status recorded in the request metrics, over HTTP/1.1 and HTTP/2 (`ProtocolParity.StreamedResponseMetricsRecordTheStatusSent`): [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
- Streaming compression: [tests/http-compression_test.cpp](../../tests/http-compression_test.cpp).
- A body beyond or short of its declared `contentLength()`, a declared length of 0 for `GET`, `HEAD`, HTTP/1.0 and with compression, and forbidden trailers (`HttpStreaming.BodyBeyondItsDeclaredLengthIsCut`, `HttpStreaming.BodyShorterThanItsDeclaredLengthClosesTheConnection`, `HttpStreaming.DeclaredLengthOfZeroIsAnEmptyBody`, `HttpStreaming.ForbiddenTrailersAreRejected`): [tests/http-core_test.cpp](../../tests/http-core_test.cpp); over HTTP/1.1 and HTTP/2 (`ProtocolParity.StreamedBodyNotMatchingItsDeclaredLengthFails`): [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
