#pragma once

#include "aeronet/http-message-data.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/chunk-buffer-pool.hpp"
#include "aeronet/raw-bytes.hpp"
#endif

namespace aeronet::internal {

struct SharedBuffers {
  // To avoid unbounded memory growth
  void shrink_to_fit() {
    buf.shrink_to_fit();
    decompressedBody.shrink_to_fit();
    trailersOrTraceEcho.shrink_to_fit();
    response.shrink_to_fit();
    sv.shrink_to_fit();
#ifdef AERONET_ENABLE_HTTP2
    chunkBuffers.releaseUnused();
#endif
  }

  // Keeps the buffer of an output that nothing reads anymore for the next reads of files, if it can hold them.
  void recycle([[maybe_unused]] HttpMessageData&& output) noexcept {
#ifdef AERONET_ENABLE_HTTP2
    chunkBuffers.recycle(RawBytes(output.releaseBuffer()));
#endif
  }

  RawChars buf;  // can be used for any kind of temporary buffer
  // Decompressed body of the request being served. The connection of an async handler that suspends takes it over (see
  // Http1Pipeline::resumeAsyncHandler()).
  RawChars decompressedBody;
  // Two mutually exclusive uses: the request trailers preserved during the decompression of a chunked body, and the
  // head of the HTTP/1 TRACE request being served, as received (see CopyTraceEcho()), only echoed without body.
  RawChars32 trailersOrTraceEcho;
  // Empty buffer of a sent HTTP/1 response, taken by the next one (see ConnectionIo::recycle() and
  // HttpRequestView::makeResponse()).
  RawChars response;
  StringViewBuffer sv;  // scratch views for chunked decoding and protocol gather writes
#ifdef AERONET_ENABLE_HTTP2
  http2::ChunkBufferPool chunkBuffers;  // for the files sent over HTTP/2
#endif
};

}  // namespace aeronet::internal
