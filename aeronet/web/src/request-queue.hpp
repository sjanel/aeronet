#pragma once

#include <quickjs.h>

#include <cstddef>
#include <cstdint>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/vector.hpp"
#include "cors.hpp"
#include "memory-budget.hpp"
#include "page-request.hpp"

namespace aeronet::internal {

// The requests of the scripts of a page (fetch(), XMLHttpRequest, navigator.sendBeacon()) not sent yet: the page loop
// sends them one at a time, as tasks between the others, in the order the scripts made them. Each holds the
// JavaScript callback of its response, freed with it. Their native memory is counted in the budget of the page.
class RequestQueue {
 public:
  // A copy of a request, with the JavaScript callback of its response.
  struct Request {
    using trivially_relocatable = amc::is_trivially_relocatable<RawChars>::type;

    // Without callback. Throws std::bad_alloc on memory exhaustion.
    explicit Request(const PageRequest& request);

    // Valid as long as the characters.
    [[nodiscard]] PageRequest view() const noexcept;

    RawChars chars;    // the URL, the URL of the referrer, the headers, then the body, of the sizes below
    JSValue callback;  // owned by the queue until taken
    std::size_t urlSize;
    std::size_t referrerUrlSize;
    std::size_t headersSize;
    http::Method method;
    RequestMode mode;
    RequestCredentials credentials;
  };

  RequestQueue(JSContext* pCtx, MemoryBudget& memory) noexcept : _pCtx(pCtx), _pMemory(&memory) {}

  RequestQueue(const RequestQueue&) = delete;
  RequestQueue& operator=(const RequestQueue&) = delete;
  RequestQueue(RequestQueue&&) = delete;
  RequestQueue& operator=(RequestQueue&&) = delete;

  ~RequestQueue();

  // Counts a request about to be made: false, nothing counted, when the document already made 'maxRequests'.
  [[nodiscard]] bool admit(uint32_t maxRequests) noexcept {
    if (_made >= maxRequests) {
      return false;
    }
    ++_made;
    return true;
  }

  // Queues a copy of 'request', whose callback is 'callback' (a new reference is kept). Returns its id (positive), 0
  // when the page cannot hold it (nothing queued).
  [[nodiscard]] int32_t add(const PageRequest& request, JSValueConst callback);

  // Removes the request 'id' if not sent yet.
  void cancel(int32_t id) noexcept;

  [[nodiscard]] bool empty() const noexcept { return _pending.empty(); }

  // Takes the oldest request, whose callback the caller then owns. The queue must not be empty.
  [[nodiscard]] Request takeNext() noexcept;

 private:
  struct Pending {
    using trivially_relocatable = amc::is_trivially_relocatable<Request>::type;

    Request request;
    int32_t id;
  };

  // The native memory of a request of 'charsSize' characters.
  static std::size_t Memory(std::size_t charsSize) noexcept;

  vector<Pending> _pending;
  JSContext* _pCtx;
  MemoryBudget* _pMemory;
  uint32_t _made{};
  int32_t _nextId{1};
};

}  // namespace aeronet::internal
