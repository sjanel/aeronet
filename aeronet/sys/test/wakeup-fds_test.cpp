// Portable (Linux, macOS, Windows) checks of EventFd and TimerFd watched by an EventLoop, as the server watches them.

#include <gtest/gtest.h>

#ifndef AERONET_WINDOWS
#include <thread>
#endif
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

#ifdef AERONET_WINDOWS
TEST(WakeupFdsTest, ArmedTimerFdNeverFires) {
  const TimerFd timer;
  timer.armPeriodic(1ms);
  EXPECT_FALSE(IsReadable(timer.fd(), 20ms));
  timer.armPeriodic(0ms);
  timer.drain();
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
}
#else
TEST(WakeupFdsTest, ArmedTimerFdFiresUntilDisabled) {
  const TimerFd timer;
  timer.armPeriodic(1ms);
  for (int round = 0; round < 3; ++round) {
    ASSERT_TRUE(IsReadable(timer.fd(), 5s)) << round;
    timer.drain();
  }
  timer.armPeriodic(0ms);
  timer.drain();
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));

  timer.armPeriodic(-1ms);  // already disabled
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
  timer.armPeriodic(1ms);
  EXPECT_TRUE(IsReadable(timer.fd(), 5s));
}

TEST(WakeupFdsTest, DrainTakesAllTheExpirations) {
  static constexpr auto kInterval = 50ms;
  const TimerFd timer;
  const auto start = std::chrono::steady_clock::now();
  timer.armPeriodic(kInterval);
  std::this_thread::sleep_for((2 * kInterval) + 10ms);  // two expirations
  EXPECT_TRUE(IsReadable(timer.fd(), 5s));
  timer.drain();
  const bool readable = IsReadable(timer.fd(), 0ms);
  if (std::chrono::steady_clock::now() - start < 3 * kInterval) {  // before the third one, unless on a slow machine
    EXPECT_FALSE(readable);
  }
  EXPECT_TRUE(IsReadable(timer.fd(), 5s));
}

TEST(WakeupFdsTest, ArmingAgainReplacesTheInterval) {
  const TimerFd timer;
  timer.armPeriodic(1h);
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
  timer.armPeriodic(1ms);
  EXPECT_TRUE(IsReadable(timer.fd(), 5s));
  timer.armPeriodic(1h);
  timer.drain();
  EXPECT_FALSE(IsReadable(timer.fd(), 5ms));
}

// The timer wakes up a loop whose own poll timeout is much longer, as the maintenance of the server needs.
TEST(WakeupFdsTest, TimerFdInterruptsALongPoll) {
  const TimerFd timer;
  EventLoop loop(PollTimeoutPolicy{.baseTimeout = 30s});
  loop.addOrThrow(EventLoop::EventFd{timer.fd(), EventIn});
  timer.armPeriodic(5ms);
  const auto start = std::chrono::steady_clock::now();
  for (int round = 0; round < 2; ++round) {
    const auto events = loop.poll();
    ASSERT_EQ(events.size(), 1U) << round;
    EXPECT_EQ(events.front().fd, timer.fd());
    EXPECT_EQ(events.front().eventBmp, EventIn);
    timer.drain();
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 20s);
}
#endif

}  // namespace aeronet
