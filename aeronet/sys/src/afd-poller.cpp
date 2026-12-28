#include "afd-poller.hpp"

#include <winsock2.h>
// After winsock2.h, which defines the types they use
#include <mswsock.h>
#include <windows.h>
#undef DELETE

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/system-error.hpp"

namespace aeronet::internal {

namespace {

// The interface of the poll request of AFD, which no header of the SDK declares.
constexpr DWORD kIoctlAfdPoll = 0x00012024;

constexpr ULONG kAfdPollReceive = 0x0001;
constexpr ULONG kAfdPollSend = 0x0004;
constexpr ULONG kAfdPollDisconnect = 0x0008;  // the peer shut down its side
constexpr ULONG kAfdPollAbort = 0x0010;       // the connection was reset
constexpr ULONG kAfdPollLocalClose = 0x0020;  // the socket was closed by this process
constexpr ULONG kAfdPollAccept = 0x0080;
constexpr ULONG kAfdPollConnectFail = 0x0100;

// Of a request ended by CancelIoEx(). STATUS_CANCELLED is only defined by ntstatus.h, which conflicts with windows.h.
constexpr DWORD kStatusCancelled = 0xC0000120;

struct AfdPollHandleInfo {
  HANDLE handle;
  ULONG events;
  LONG status;
};

template <std::size_t N>
struct AfdPollInfo {
  LARGE_INTEGER timeout;
  ULONG nbHandles;
  ULONG exclusive;
  AfdPollHandleInfo handles[N];
};

// The errors are always watched, as epoll does. Not the urgent data (AFD_POLL_RECEIVE_EXPEDITED), which WSAPoll()
// reports for POLLIN: recv() does not read it, so that a client sending some would keep the event loop busy.
constexpr ULONG EventBmpToAfdEvents(EventBmp bmp) noexcept {
  ULONG events = kAfdPollAbort | kAfdPollConnectFail | kAfdPollLocalClose;
  if ((bmp & EventIn) != 0U) {
    events |= kAfdPollReceive | kAfdPollAccept | kAfdPollDisconnect;
  }
  if ((bmp & EventRdHup) != 0U) {
    events |= kAfdPollDisconnect;
  }
  if ((bmp & EventOut) != 0U) {
    events |= kAfdPollSend;
  }
  return events;
}

// The events as epoll reports them, limited to 'interest' besides the errors.
constexpr EventBmp AfdEventsToEventBmp(ULONG events, EventBmp interest) noexcept {
  EventBmp bmp = 0;
  if ((events & (kAfdPollReceive | kAfdPollAccept)) != 0U) {
    bmp |= EventIn;
  }
  if ((events & kAfdPollDisconnect) != 0U) {
    bmp |= EventIn | EventRdHup;
  }
  if ((events & (kAfdPollSend | kAfdPollConnectFail)) != 0U) {
    bmp |= EventOut;
  }
  bmp &= interest;
  if ((events & (kAfdPollAbort | kAfdPollConnectFail)) != 0U) {
    bmp |= EventErr | EventHup;
  }
  return bmp;
}

HANDLE ToHandle(NativeHandle fd) noexcept { return reinterpret_cast<HANDLE>(fd); }

// The socket that an ioctl of Winsock returns for 'fd', kInvalidHandle on failure (see LastSystemError()).
NativeHandle RelatedSocket(NativeHandle fd, DWORD ioctl) noexcept {
  NativeHandle related = kInvalidHandle;
  DWORD nbBytes = 0;
  if (::WSAIoctl(fd, ioctl, nullptr, 0, &related, sizeof(related), &nbBytes, nullptr, nullptr) == SOCKET_ERROR) {
    return kInvalidHandle;
  }
  return related;
}

// The socket of the Winsock provider of Windows behind 'fd', which AFD knows: another one if a third party (antivirus,
// VPN) layered its own provider. kInvalidHandle on failure (see LastSystemError()).
NativeHandle BaseSocket(NativeHandle fd) noexcept {
  // Microsoft asks these providers to let SIO_BASE_HANDLE through, but some fail it. They still give the socket of the
  // layer below, whose provider may answer (as in wepoll).
  static constexpr int kMaxLayers = 16;
  for (int layer = 0; layer < kMaxLayers; ++layer) {
    const NativeHandle base = RelatedSocket(fd, SIO_BASE_HANDLE);
    if (base != kInvalidHandle) {
      return base;
    }
    const int err = LastSystemError();
    const NativeHandle below = RelatedSocket(fd, SIO_BSP_HANDLE_POLL);
    if (below == kInvalidHandle || below == fd) {
      ::WSASetLastError(err);
      break;
    }
    fd = below;
  }
  return kInvalidHandle;
}

}  // namespace

struct AfdPoller::Registration {
  // Written by the kernel until the completion of the request is dequeued, as pollInfo.
  OVERLAPPED overlapped{};
  AfdPollInfo<1> pollInfo{};
  HANDLE helper = nullptr;
  Registration* pNext = nullptr;
  NativeHandle fd = kInvalidHandle;  // kInvalidHandle once removed
  NativeHandle baseSocket = kInvalidHandle;
  EventBmp interest = 0;
  ULONG armedEvents = 0;   // of the request in the kernel, 0 if none
  bool armFailed = false;  // the last request could not be sent
};

// One helper for all the sockets would do, but the kernel looks for a request to cancel among all the ones of its
// handle: 190 us with 4096 of them, 3 us with 32.
struct AfdPoller::Group {
  static constexpr std::size_t kNbRegistrations = 32;

  Helper helper;
  Registration registrations[kNbRegistrations];
};

void AfdPoller::List::push(Registration* pRegistration) noexcept {
  pRegistration->pNext = nullptr;
  if (pLast == nullptr) {
    pFirst = pRegistration;
  } else {
    pLast->pNext = pRegistration;
  }
  pLast = pRegistration;
}

AfdPoller::AfdPoller()
    : _port(reinterpret_cast<NativeHandle>(::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1)),
            BaseFd::HandleKind::Win32Handle) {
  if (_port.fd() == 0) {  // not INVALID_HANDLE_VALUE, the closed state of BaseFd
    const auto err = static_cast<int>(::GetLastError());
    (void)_port.release();
    ThrowSystemError(err, "I/O completion port creation failed");
  }
}

AfdPoller::~AfdPoller() {
  for (const auto& pGroup : _groups) {
    ::CancelIoEx(pGroup->helper.handle, nullptr);
  }
  // The kernel writes to the registrations until their requests are completed.
  static constexpr DWORD kMaxWaitMs = 5000;
  OVERLAPPED_ENTRY entries[64];
  while (_nbArmed != 0) {
    ULONG nbEntries = 0;
    if (::GetQueuedCompletionStatusEx(ToHandle(_port.fd()), entries, static_cast<ULONG>(std::size(entries)), &nbEntries,
                                      kMaxWaitMs, FALSE) == 0) [[unlikely]] {
      log::critical("{} poll requests not cancelled (error {}): their memory is not freed", _nbArmed, ::GetLastError());
      for (auto& pGroup : _groups) {
        (void)pGroup.release();
      }
      return;
    }
    _nbArmed -= nbEntries;
  }
}

int AfdPoller::Helper::open() noexcept {
  socket = BaseFd(
      ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
  const NativeHandle base = socket ? BaseSocket(socket.fd()) : kInvalidHandle;
  if (base == kInvalidHandle) {
    return LastSystemError();
  }
  handle = ToHandle(base);
  return 0;
}

int AfdPoller::addGroup() {
  if (_recentHelper.handle == nullptr) {
    if (const int err = _recentHelper.open(); err != 0) {
      return err;
    }
  }
  auto pGroup = std::make_unique<Group>();
  if (const int err = pGroup->helper.open(); err != 0) {
    return err;
  }
  if (::CreateIoCompletionPort(pGroup->helper.handle, ToHandle(_port.fd()), 0, 0) == nullptr) {
    return static_cast<int>(::GetLastError());
  }
  Group& group = *_groups.emplace_back(std::move(pGroup));
  for (Registration& registration : group.registrations) {
    registration.helper = group.helper.handle;
    registration.pNext = std::exchange(_pFree, &registration);
  }
  return 0;
}

int AfdPoller::add(EventLoop::EventFd event) {
  const NativeHandle baseSocket = BaseSocket(event.fd);
  if (baseSocket == kInvalidHandle) {
    return LastSystemError();
  }
  if (_pFree == nullptr) {
    if (const int err = addGroup(); err != 0) {
      return err;
    }
  }
  del(event.fd, false);
  _registrations.emplace(event.fd, _pFree);

  Registration& registration = *std::exchange(_pFree, _pFree->pNext);
  registration.fd = event.fd;
  registration.baseSocket = baseSocket;
  registration.interest = event.eventBmp;
  registration.armFailed = false;
  _toArm.push(&registration);
  return 0;
}

bool AfdPoller::mod(EventLoop::EventFd event) {
  const auto it = _registrations.find(event.fd);
  if (it == _registrations.end()) {
    return false;
  }
  Registration& registration = *it->second;
  registration.interest = event.eventBmp;
  // A request for more events than the new ones is kept: complete() ignores the others.
  if ((EventBmpToAfdEvents(event.eventBmp) & ~registration.armedEvents) != 0U) {
    cancel(registration);
  }
  return true;
}

bool AfdPoller::del(NativeHandle fd, bool closing) {
  const auto it = _registrations.find(fd);
  if (it == _registrations.end()) {
    return false;
  }
  Registration& registration = *it->second;
  _registrations.erase(it);
  registration.fd = kInvalidHandle;
  if (!closing) {
    cancel(registration);
  }
  return true;
}

void AfdPoller::cancel(Registration& registration) noexcept {
  // Fails if the request has just completed: its completion is dequeued by the next wait() in both cases.
  if (registration.armedEvents != 0U) {
    ::CancelIoEx(registration.helper, &registration.overlapped);
  }
}

uint32_t AfdPoller::pollRecent(EventLoop::EventFd* pEvents, uint32_t capacity) noexcept {
  static constexpr std::size_t kMaxPolled = 64;
  uint32_t nbEvents = 0;
  Registration* pNext = std::exchange(_toArm, {}).pFirst;
  while (pNext != nullptr) {
    Registration* polled[kMaxPolled];
    AfdPollInfo<kMaxPolled> pollInfo;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    uint32_t nbPolled = 0;
    while (pNext != nullptr && nbPolled < kMaxPolled) {
      Registration& registration = *std::exchange(pNext, pNext->pNext);
      if (registration.fd == kInvalidHandle) {
        registration.pNext = std::exchange(_pFree, &registration);
        continue;
      }
      pollInfo.handles[nbPolled] = {.handle = ToHandle(registration.baseSocket),
                                    .events = EventBmpToAfdEvents(registration.interest),
                                    .status = 0};
      polled[nbPolled++] = &registration;
    }

    // The request of a single socket would cost as much as the one that waits for it.
    uint32_t nbReady = 0;
    if (nbPolled > 1U && nbPolled <= capacity - nbEvents) {
      pollInfo.timeout.QuadPart = 0;
      pollInfo.nbHandles = nbPolled;
      pollInfo.exclusive = 0;
      const auto size =
          static_cast<DWORD>(offsetof(AfdPollInfo<kMaxPolled>, handles) + (nbPolled * sizeof(AfdPollHandleInfo)));
      OVERLAPPED overlapped{};
      // Fails if one of the sockets is closed: arm() then finds which one.
      bool done = ::DeviceIoControl(_recentHelper.handle, kIoctlAfdPoll, &pollInfo, size, &pollInfo, size, nullptr,
                                    &overlapped) != 0;
      if (!done && ::GetLastError() == ERROR_IO_PENDING) [[unlikely]] {
        // Never seen without a timeout, but the kernel must not write to the stack once this function returned.
        DWORD nbBytes = 0;
        done = ::GetOverlappedResult(_recentHelper.handle, &overlapped, &nbBytes, TRUE) != 0;
      }
      if (done) {
        nbReady = pollInfo.nbHandles;
      }
    }
    // The ready sockets come first in the array, in the order of the request.
    for (uint32_t pos = 0, readyPos = 0; pos < nbPolled; ++pos) {
      Registration& registration = *polled[pos];
      if (readyPos < nbReady && pollInfo.handles[readyPos].handle == ToHandle(registration.baseSocket)) {
        const EventBmp bmp = toReport(registration, pollInfo.handles[readyPos].events);
        ++readyPos;
        _toArm.push(&registration);
        if (bmp != 0U) {
          std::construct_at(pEvents + nbEvents, registration.fd, bmp);
          ++nbEvents;
        }
      } else {
        arm(registration);
      }
    }
  }
  return nbEvents;
}

void AfdPoller::arm(Registration& registration) noexcept {
  const ULONG events = EventBmpToAfdEvents(registration.interest);
  registration.overlapped = {};
  registration.pollInfo.timeout.QuadPart = std::numeric_limits<LONGLONG>::max();
  registration.pollInfo.nbHandles = 1;
  registration.pollInfo.exclusive = 0;
  registration.pollInfo.handles[0] = {.handle = ToHandle(registration.baseSocket), .events = events, .status = 0};
  // A condition that already holds completes the request at once, in the completion port as well.
  if (::DeviceIoControl(registration.helper, kIoctlAfdPoll, &registration.pollInfo, sizeof(registration.pollInfo),
                        &registration.pollInfo, sizeof(registration.pollInfo), nullptr,
                        &registration.overlapped) == 0) {
    const DWORD err = ::GetLastError();
    if (err != ERROR_IO_PENDING) [[unlikely]] {
      if (err == ERROR_INVALID_HANDLE) {
        forget(registration);
      } else if (!std::exchange(registration.armFailed, true)) {
        log::error("poll request of fd # {} failed (error {}), retried until it succeeds", registration.fd, err);
      }
      _toArm.push(&registration);
      return;
    }
  }
  registration.armedEvents = events;
  registration.armFailed = false;
  ++_nbArmed;
}

EventBmp AfdPoller::complete(Registration& registration) noexcept {
  assert(registration.armedEvents != 0U);
  registration.armedEvents = 0;
  --_nbArmed;
  _toArm.push(&registration);
  const auto status = static_cast<DWORD>(registration.overlapped.Internal);
  if (registration.fd == kInvalidHandle || status == kStatusCancelled) {
    return 0;  // removed, or watched for other events since
  }
  if (status != 0) [[unlikely]] {
    log::error("poll request of fd # {} completed with status 0x{:x}", registration.fd, status);
    return EventErr;
  }
  return toReport(registration, registration.pollInfo.handles[0].events);
}

EventBmp AfdPoller::toReport(Registration& registration, ULONG afdEvents) noexcept {
  if ((afdEvents & kAfdPollLocalClose) != 0U) {
    forget(registration);
    return 0;
  }
  return AfdEventsToEventBmp(afdEvents, registration.interest);
}

void AfdPoller::forget(Registration& registration) noexcept {
  log::debug("fd # {} closed without being removed from the event loop", registration.fd);
  _registrations.erase(registration.fd);
  registration.fd = kInvalidHandle;
}

int AfdPoller::wait(void* pBuffer, uint32_t capacity, int timeoutMs) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = timeoutMs == 0 ? Clock::time_point{} : Clock::now() + std::chrono::milliseconds{timeoutMs};
  // The events are written from its start, before the entries not read yet: they are not larger.
  auto* pEvents = static_cast<EventLoop::EventFd*>(pBuffer);
  for (auto waitMs = static_cast<DWORD>(timeoutMs);;) {
    uint32_t nbEvents = pollRecent(pEvents, capacity);
    if (nbEvents != 0U) {
      waitMs = 0;
    } else if (_toArm.pFirst != nullptr) [[unlikely]] {
      // No request watches these sockets (a lack of kernel resources, or closed ones): tried again without waiting for
      // the event of another socket.
      static constexpr DWORD kArmRetryDelayMs = 10;
      waitMs = std::min(waitMs, kArmRetryDelayMs);
    }
    ULONG nbEntries = 0;
    if (nbEvents != capacity) {
      // Also with events: the sockets that are always ready must not hide the others.
      auto* pEntries = static_cast<OVERLAPPED_ENTRY*>(pBuffer) + nbEvents;
      if (::GetQueuedCompletionStatusEx(ToHandle(_port.fd()), pEntries, capacity - nbEvents, &nbEntries, waitMs,
                                        FALSE) == 0) {
        if (::GetLastError() != WAIT_TIMEOUT) [[unlikely]] {
          return -1;
        }
        nbEntries = 0;
      }
      for (ULONG entryPos = 0; entryPos < nbEntries; ++entryPos) {
        // overlapped is the first member.
        auto& registration = *reinterpret_cast<Registration*>(pEntries[entryPos].lpOverlapped);
        if (const EventBmp bmp = complete(registration); bmp != 0U) {
          std::construct_at(pEvents + nbEvents, registration.fd, bmp);
          ++nbEvents;
        }
      }
    }
    if (nbEvents != 0U) {
      return static_cast<int>(nbEvents);
    }
    // Only completions without event to report (their sockets are polled again first), or a wait that ended early: up
    // to one tick of the system clock (about 15.6 ms).
    const auto remaining = timeoutMs == 0 ? Clock::duration::zero() : deadline - Clock::now();
    if (remaining > Clock::duration::zero()) {
      waitMs = static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count());
    } else if (nbEntries != 0) {
      waitMs = 0;
    } else {
      return 0;
    }
  }
}

}  // namespace aeronet::internal
