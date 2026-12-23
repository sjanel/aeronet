// Portable (Linux, macOS, Windows) checks of EventFd and TimerFd watched by an EventLoop, as the server watches them.

#include <gtest/gtest.h>

#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/event-fd.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/timer-fd.hpp"

namespace aeronet {

namespace {

using namespace std::chrono_literals;

// Tells whether 'fd' is readable, or becomes so before 'timeout'.
bool IsReadable(NativeHandle fd, std::chrono::milliseconds timeout) {
  EventLoop loop(PollTimeoutPolicy{.baseTimeout = 1ms});
  loop.addOrThrow(EventLoop::EventFd{fd, EventIn});
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    if (!loop.poll().empty()) {
      return true;
    }
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

}  // namespace

TEST(WakeupFdsTest, EventFdIsReadableFromSendToRead) {
  const EventFd wakeup;
  ASSERT_NE(wakeup.fd(), kInvalidHandle);
  EXPECT_FALSE(IsReadable(wakeup.fd(), 0ms));
  wakeup.read();  // does not block without any event
  for (int round = 0; round < 2; ++round) {
    wakeup.send();
    // The byte of a socket pair (Windows) may take some time to arrive.
    ASSERT_TRUE(IsReadable(wakeup.fd(), 5s)) << round;
    wakeup.read();
    EXPECT_FALSE(IsReadable(wakeup.fd(), 0ms)) << round;
  }
}

TEST(WakeupFdsTest, MovedEventFdKeepsBothEnds) {
  EventFd source;
  const NativeHandle fd = source.fd();
  const EventFd wakeup(std::move(source));
  EXPECT_EQ(wakeup.fd(), fd);
  wakeup.send();
  EXPECT_TRUE(IsReadable(wakeup.fd(), 5s));
}

TEST(WakeupFdsTest, TimerFdIsQuietUntilArmed) {
  TimerFd source;
  const NativeHandle fd = source.fd();
  ASSERT_NE(fd, kInvalidHandle);
  const TimerFd timer(std::move(source));
  EXPECT_EQ(timer.fd(), fd);
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
  timer.drain();  // does not block without any expiration
}

TEST(WakeupFdsTest, ArmedTimerFdOnlyFiresOnLinux) {
  const TimerFd timer;
  timer.armPeriodic(1ms);
#ifdef AERONET_LINUX
  EXPECT_TRUE(IsReadable(timer.fd(), 5s));
#else
  EXPECT_FALSE(IsReadable(timer.fd(), 20ms));
#endif
  timer.armPeriodic(0ms);
  timer.drain();
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
}

}  // namespace aeronet
