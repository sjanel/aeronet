#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

class HttpRequestView;

/// Abstract transport backend for HttpResponseWriter.
///
/// The writer delegates all protocol-specific operations (header serialization,
/// body framing, stream end) to an IWriterTransport implementation:
///  - Http1WriterTransport: HTTP/1.1 chunked / fixed-length framing over a TCP socket.
///  - Http2WriterTransport: HTTP/2 HEADERS + DATA frames over an h2 stream.
///
/// Implementations must be stack-allocated alongside the writer; lifetimes are tied
/// to the streaming handler invocation scope.
class IWriterTransport {
 public:
  /// The declaredLength of a body whose length is not known when the headers are sent (chunked or close-delimited).
  /// 0 is a declared length: an empty body.
  static constexpr std::size_t kNoDeclaredLength = std::numeric_limits<std::size_t>::max();

  virtual ~IWriterTransport() = default;

  /// Run the response middleware of the route, then apply its CORS policy, on the head of the response.
  /// Called once, when the head is about to be sent, before emitHeaders(): the status and the headers the middleware
  /// leaves decide whether the response has content, whether it is compressed and how it is framed.
  /// @param response  The HttpResponse containing accumulated headers/status.
  /// @param request   The originating request.
  virtual void prepareHead(HttpResponse& response, const HttpRequestView& request) = 0;

  /// Emit the response headers to the peer.
  /// Called lazily on the first body write or on end(), right after prepareHead().
  /// @param response  The HttpResponse containing accumulated headers/status.
  ///                  The transport may mutate it (e.g. add protocol-specific headers).
  /// @param request   The originating request.
  /// @param declaredLength  The declared Content-Length, kNoDeclaredLength if none (chunked/unknown).
  /// @param isHead    Whether no content will be sent: HEAD request, or a status code without content (1xx, 204, 304).
  /// @return true on success, false if the connection/stream is dead.
  virtual bool emitHeaders(HttpResponse& response, const HttpRequestView& request, std::size_t declaredLength,
                           bool isHead) = 0;

  /// Emit a body data chunk.
  /// The transport applies the appropriate framing (HTTP/1.1 chunked encoding, HTTP/2 DATA frames).
  /// @param data  Raw body bytes (already compressed if compression is active).
  /// @return true on success (data queued), false on backpressure / fatal error.
  virtual bool emitData(std::string_view data) = 0;

  /// Emit the end of the response stream.
  /// For HTTP/1.1: emits the final zero-length chunk and optional trailers.
  /// For HTTP/2: emits trailers as a HEADERS frame with END_STREAM, or a DATA frame with END_STREAM.
  /// @param trailers  Pre-formatted trailer data (may be empty).
  /// @return true on success, false on error.
  virtual bool emitEnd(RawChars trailers) = 0;

  /// Return the identifier integer for log messages.
  [[nodiscard]] virtual uint32_t logId() const = 0;

 protected:
  IWriterTransport() = default;
};

}  // namespace aeronet
