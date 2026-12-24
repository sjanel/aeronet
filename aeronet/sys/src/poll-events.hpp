#pragma once

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#else
#include <poll.h>
#endif

#include "aeronet/event.hpp"

namespace aeronet {

// NOLINTBEGIN(misc-include-cleaner) the POLL* constants are the ones of <poll.h>

// The events to give to poll() (WSAPoll() on Windows) to wait for EventIn and EventOut: the other ones are not
// settable.
constexpr short EventBmpToPollEvents(EventBmp bmp) noexcept {
  unsigned events = 0;
  if ((bmp & EventIn) != 0U) {
    events |= static_cast<unsigned>(POLLIN);
  }
  if ((bmp & EventOut) != 0U) {
    events |= static_cast<unsigned>(POLLOUT);
  }
  return static_cast<short>(events);
}

// The events signaled by poll() (WSAPoll() on Windows).
constexpr EventBmp PollReventsToEventBmp(short revents) noexcept {
  const auto isSet = [bits = static_cast<unsigned>(revents)](unsigned mask) { return (bits & mask) != 0U; };
  EventBmp bmp = 0;
  if (isSet(POLLIN)) {
    bmp |= EventIn;
  }
  if (isSet(POLLOUT)) {
    bmp |= EventOut;
  }
  if (isSet(POLLERR) || isSet(POLLNVAL)) {
    bmp |= EventErr;
  }
  if (isSet(POLLHUP)) {
    bmp |= EventHup | EventRdHup;
  }
  return bmp;
}

// NOLINTEND(misc-include-cleaner)

}  // namespace aeronet
