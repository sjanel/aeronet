#include "aeronet/internal/http2-stream-request.hpp"

#include <cstddef>

namespace aeronet::internal {

namespace {

// Largest buffer that a recycled request keeps: the ones that grew larger (for a large body or header block) are
// released, so that the requests kept by the event loop stay small.
constexpr std::size_t kMaxRecycledBufferBytes = 16UL << 10U;  // 16 KiB

}  // namespace

void Http2StreamRequest::clear() noexcept {
  request.reset();
  if (bodyBuffer.capacity() <= kMaxRecycledBufferBytes) {
    bodyBuffer.clear();
  } else {
    bodyBuffer = {};
  }
  declaredBodyLength = kUnknownBodyLength;
  if (storage.capacity() <= kMaxRecycledBufferBytes) {
    storage.clear();
  } else {
    storage.reset();
  }
  bodyContext = {};
  requestMiddlewareRan = false;
}

}  // namespace aeronet::internal
