#pragma once

#include <cassert>
#include <concepts>
#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

namespace aeronet {

// Types that can be awaited in a RequestTask coroutine: the awaitables of aeronet (HttpRequestView::bodyAwaitable(),
// readBodyAsync() and deferWork(), declaring an AeronetAwaitableTag type), std::suspend_always and std::suspend_never.
// The server resumes right away a coroutine suspended by any other awaitable: one resuming the coroutine by itself
// (from another thread for instance) would resume it twice. A custom awaitable may declare AeronetAwaitableTag if it
// never suspends, or if it resumes the coroutine before returning from its await_suspend().
template <class Awaitable>
concept RequestTaskAwaitable = requires {
  typename Awaitable::AeronetAwaitableTag;
} || std::same_as<Awaitable, std::suspend_always> || std::same_as<Awaitable, std::suspend_never>;

namespace detail {

template <class Awaitable>
Awaitable&& CheckRequestTaskAwaitable(Awaitable&& awaitable) noexcept {
  static_assert(RequestTaskAwaitable<std::remove_cvref_t<Awaitable>>,
                "Unsupported awaitable in a RequestTask coroutine (see RequestTaskAwaitable)");
  return std::forward<Awaitable>(awaitable);
}

// The part of the promise of a RequestTask that does not depend on the type of its result.
struct RequestTaskPromiseBase {
  // Not static: the coroutine machinery calls them on the promise, which readability-static-accessed-through-instance
  // would then report in every coroutine.
  // NOLINTBEGIN(readability-convert-member-functions-to-static)
  std::suspend_always initial_suspend() noexcept { return {}; }
  std::suspend_always final_suspend() noexcept { return {}; }
  // NOLINTEND(readability-convert-member-functions-to-static)

  template <class Awaitable>
  Awaitable&& await_transform(Awaitable&& awaitable) noexcept {
    return CheckRequestTaskAwaitable(std::forward<Awaitable>(awaitable));
  }

  void unhandled_exception() noexcept { _exception = std::current_exception(); }

  void rethrowIfNeeded() const {
    if (_exception) {
      std::rethrow_exception(_exception);
    }
  }

  std::exception_ptr _exception;
};

template <class T>
struct RequestTaskPromise : RequestTaskPromiseBase {
  void return_value(T value) noexcept(std::is_nothrow_move_constructible_v<T>) { _value.emplace(std::move(value)); }

  T&& consumeResult() {
    rethrowIfNeeded();
    return std::move(*_value);
  }

  // std::optional: T does not need to be default constructible, and its default construction may be costly.
  std::optional<T> _value;
};

template <>
struct RequestTaskPromise<void> : RequestTaskPromiseBase {
  void return_void() const noexcept {}

  void consumeResult() const { rethrowIfNeeded(); }
};

}  // namespace detail

template <class T>
class RequestTask {
 public:
  struct promise_type : detail::RequestTaskPromise<T> {
    RequestTask get_return_object() noexcept {
      return RequestTask{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
  };

  RequestTask() noexcept = default;
  explicit RequestTask(std::coroutine_handle<promise_type> handle) noexcept : _coro(handle) {}

  RequestTask(RequestTask&& other) noexcept : _coro(std::exchange(other._coro, {})) {}
  RequestTask& operator=(RequestTask&& other) noexcept {
    if (this != &other) {
      reset();
      _coro = std::exchange(other._coro, {});
    }
    return *this;
  }

  RequestTask(const RequestTask&) = delete;
  RequestTask& operator=(const RequestTask&) = delete;

  ~RequestTask() { reset(); }

  [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(_coro); }
  [[nodiscard]] bool done() const noexcept { return !_coro || _coro.done(); }

  /// Returns the address of the internal coroutine handle (opaque pointer for identity comparison).
  [[nodiscard]] void* coroutineAddress() const noexcept { return _coro ? _coro.address() : nullptr; }

  void resume() {
    if (_coro) {
      _coro.resume();
    }
  }

  /// Runs the coroutine to its end, then returns its result or rethrows its exception.
  /// The task must be valid(), except a RequestTask<void>: nothing is done if it is empty.
  T runSynchronously() {
    if constexpr (std::is_void_v<T>) {
      if (!valid()) {
        return;
      }
    }
    assert(valid());
    while (!_coro.done()) {
      _coro.resume();
    }
    return _coro.promise().consumeResult();
  }

  void reset() noexcept {
    if (_coro) {
      _coro.destroy();
      _coro = {};
    }
  }

  [[nodiscard]] std::coroutine_handle<promise_type> release() noexcept { return std::exchange(_coro, {}); }

 private:
  std::coroutine_handle<promise_type> _coro;
};

}  // namespace aeronet
