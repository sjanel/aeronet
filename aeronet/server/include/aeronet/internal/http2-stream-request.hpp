#pragma once

#include <cstddef>
#include <limits>

#include "aeronet/hpack.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet::internal {

/// The request of an HTTP/2 stream.
/// Allocated on the heap, so that it never moves while handled (the body bridge of the request points to bodyContext),
/// and recycled for the next streams of the event loop (see RecycledObjects), which reuse the capacity of its maps and
/// buffers.
struct Http2StreamRequest {
  /// declaredBodyLength of a request without content-length.
  static constexpr std::size_t kUnknownBodyLength = std::numeric_limits<std::size_t>::max();

  /// Make it a new request for the next stream, keeping the memory of its maps and buffers unless it grew large.
  void clear() noexcept;

  HttpRequestView request;
  RawChars bodyBuffer;
  // The content-length of the request, which its DATA frames must match (RFC 9113 §8.1.1).
  std::size_t declaredBodyLength{kUnknownBodyLength};
  // The decoded bytes of the headers and of the trailers of the request, taken over from the HPACK decoder.
  http2::DecodedHeaders::Storage storage{http2::DecodedHeaders::kStorageInitialCapacity};
  // Read position of the body for readBody() / hasMoreBody().
  HttpRequestView::AggregatedBodyContext bodyContext;
  // Whether its request middleware ran before 100 Continue was sent for its body: it does not run again with it.
  bool requestMiddlewareRan{false};
};

}  // namespace aeronet::internal
