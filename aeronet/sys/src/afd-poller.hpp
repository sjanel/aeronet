#pragma once

#include <winsock2.h>
// winsock2.h → winnt.h defines DELETE as a macro, which clashes with http::Method::DELETE.
#undef DELETE

#include <cstddef>
#include <cstdint>
#include <memory>

#include "aeronet/base-fd.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::internal {

// Level-triggered readiness of sockets on Windows, whose cost does not depend on the number of idle ones, unlike
// WSAPoll(): each socket has its own poll request in the kernel, completed in an I/O completion port.
//
// The request is IOCTL_AFD_POLL, the one that select() and WSAPoll() send to AFD, the driver of Winsock. Microsoft does
// not document it, but it is the base of the event loops of libuv (Node.js), mio (Rust) and wepoll (ZeroMQ). The
// documented equivalent, ProcessSocketNotifications(), needs Windows 11 or Server 2022.
//
// A request completes once: the next wait() polls its socket again, and so reports again a condition that still holds.
// It first polls all these recently active sockets with a single request, which does not wait: under load, most of them
// are ready again, which saves the request of each one and its completion.
class AfdPoller {
 public:
  // Throws std::system_error if the completion port cannot be created.
  AfdPoller();

  AfdPoller(const AfdPoller&) = delete;
  AfdPoller(AfdPoller&&) = delete;
  AfdPoller& operator=(const AfdPoller&) = delete;
  AfdPoller& operator=(AfdPoller&&) = delete;

  ~AfdPoller();

  // Watches a socket, instead of the closed one that had the same handle if it was not removed.
  // Returns 0, or the error code of the failure. Throws std::bad_alloc.
  [[nodiscard]] int add(EventLoop::EventFd event);

  // Replaces the events watched for a socket. Returns false if it is not watched.
  [[nodiscard]] bool mod(EventLoop::EventFd event);

  // Stops watching a socket. Returns false if it is not watched. 'closing' tells that it is closed before the next
  // wait(), which ends its request without a system call.
  bool del(NativeHandle fd, bool closing);

  // Waits up to 'timeoutMs' (never less, unless there are events) for events, written from the start of 'pBuffer',
  // which has room for 'capacity' elements of kEventSize bytes. Returns their number, or -1 on failure (see
  // GetLastError()).
  [[nodiscard]] int wait(void* pBuffer, uint32_t capacity, int timeoutMs);

  // The buffer first receives the completions, then the events in place.
  static constexpr std::size_t kEventSize = sizeof(OVERLAPPED_ENTRY);
  static_assert(sizeof(EventLoop::EventFd) <= kEventSize && alignof(EventLoop::EventFd) <= alignof(OVERLAPPED_ENTRY));

 private:
  struct Registration;
  struct Group;

  // First in, first out. A registration is in one list at most.
  struct List {
    void push(Registration* pRegistration) noexcept;

    Registration* pFirst = nullptr;
    Registration* pLast = nullptr;
  };

  // Where the poll requests are sent: a socket never bound nor connected. Not the socket polled, which would then need
  // to be associated with the completion port: it can only be with one, although several event loops may watch it.
  struct Helper {
    // Returns 0, or the error code of the failure.
    [[nodiscard]] int open() noexcept;

    BaseFd socket;
    HANDLE handle = nullptr;
  };

  [[nodiscard]] int addGroup();
  void cancel(Registration& registration) noexcept;
  // Polls the sockets of _toArm without waiting: the ready ones stay in it, up to 'capacity' events being written to
  // 'pEvents', and a request is sent for each of the others. Returns the number of events.
  [[nodiscard]] uint32_t pollRecent(EventLoop::EventFd* pEvents, uint32_t capacity) noexcept;
  void arm(Registration& registration) noexcept;
  // Returns the events to report for a completed request, 0 if none.
  [[nodiscard]] EventBmp complete(Registration& registration) noexcept;
  // Returns the events to report for the ones of AFD, 0 if none. Forgets the socket if it was closed.
  [[nodiscard]] EventBmp toReport(Registration& registration, ULONG afdEvents) noexcept;
  // Stops watching a socket already closed.
  void forget(Registration& registration) noexcept;

  BaseFd _port;
  Helper _recentHelper;  // of the requests of pollRecent(), not associated with the port
  vector<std::unique_ptr<Group>> _groups;
  FlatHashMap<NativeHandle, Registration*> _registrations;
  Registration* _pFree = nullptr;
  // The registrations without a request in the kernel, removed ones included: all the others wait for a completion.
  List _toArm;
  uint32_t _nbArmed = 0;
};

}  // namespace aeronet::internal
