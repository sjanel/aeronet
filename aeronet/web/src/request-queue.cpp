#include "request-queue.hpp"

#include <quickjs.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

#include "aeronet/amc-type-traits.hpp"
#include "memory-budget.hpp"
#include "page-request.hpp"

namespace aeronet::internal {

// Erasing the front or growing the queue is a memmove, not a move + destroy of each request.
static_assert(amc::is_trivially_relocatable_v<RequestQueue::Request>);

namespace {

std::size_t CharsSize(const PageRequest& request) noexcept {
  return request.url.size() + request.referrerUrl.size() + request.headers.size() + request.body.size();
}

}  // namespace

RequestQueue::~RequestQueue() {
  for (const Pending& pending : _pending) {
    JS_FreeValue(_pCtx, pending.request.callback);
  }
}

RequestQueue::Request::Request(const PageRequest& request)
    : chars(CharsSize(request)),
      callback(JS_UNDEFINED),
      urlSize(request.url.size()),
      referrerUrlSize(request.referrerUrl.size()),
      headersSize(request.headers.size()),
      method(request.method),
      mode(request.mode),
      credentials(request.credentials) {
  assert(request.destination == PageRequest::Destination::Fetch);
  for (const std::string_view part : {request.url, request.referrerUrl, request.headers, request.body}) {
    chars.unchecked_append(part);
  }
}

PageRequest RequestQueue::Request::view() const noexcept {
  std::string_view left = chars;
  const auto take = [&left](std::size_t size) {
    const std::string_view part = left.substr(0, size);
    left.remove_prefix(size);
    return part;
  };
  const std::string_view url = take(urlSize);
  const std::string_view referrerUrl = take(referrerUrlSize);
  const std::string_view headers = take(headersSize);
  return {
      .url = url,
      .referrerUrl = referrerUrl,
      .headers = headers,
      .body = left,
      .method = method,
      .mode = mode,
      .credentials = credentials,
  };
}

std::size_t RequestQueue::Memory(std::size_t charsSize) noexcept { return sizeof(Pending) + charsSize; }

int32_t RequestQueue::add(const PageRequest& request, JSValueConst callback) {
  const std::size_t memory = Memory(CharsSize(request));
  if (!_pMemory->canHold(memory)) {
    return 0;
  }

  // The ids only identify the pending requests: few at a time, they stay unique when they wrap around to 1.
  const int32_t id = _nextId;
  _nextId = (_nextId % std::numeric_limits<int32_t>::max()) + 1;

  _pending.emplace_back(Request(request), id).request.callback = JS_DupValue(_pCtx, callback);
  _pMemory->charge(memory);

  return id;
}

void RequestQueue::cancel(int32_t id) noexcept {
  const auto pendingIt = std::ranges::find(_pending, id, &Pending::id);
  // Already taken: its callback did not run (memory exhaustion), or did not forget it (a script replaced the delete()
  // of the sets).
  if (pendingIt == _pending.end()) {
    return;
  }

  _pMemory->release(Memory(pendingIt->request.chars.size()));
  JS_FreeValue(_pCtx, pendingIt->request.callback);
  _pending.erase(pendingIt);
}

RequestQueue::Request RequestQueue::takeNext() noexcept {
  assert(!_pending.empty());
  Request request = std::move(_pending.front().request);
  _pending.erase(_pending.begin());
  _pMemory->release(Memory(request.chars.size()));
  return request;
}

}  // namespace aeronet::internal
