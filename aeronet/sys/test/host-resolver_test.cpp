#include "aeronet/host-resolver.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <string_view>
#include <thread>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/event-fd.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/no-new-thread-scope.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_POSIX
// Its getaddrinfo override delays the resolutions.
#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

#if AERONET_WANT_MALLOC_OVERRIDES
#include <poll.h>
#include <sys/eventfd.h>
#endif

namespace aeronet::internal {

namespace {

using namespace std::chrono_literals;

// A resolution telling its requester apart.
struct TaggedResolution : HostResolution {
  TaggedResolution(std::string_view host, uint32_t requester) : HostResolution(host, 80), tag(requester) {}

  uint32_t tag;
};

std::shared_ptr<TaggedResolution> MakeResolution(std::string_view host, uint32_t tag) {
  return std::make_shared<TaggedResolution>(host, tag);
}

uint32_t TagOf(const std::shared_ptr<HostResolution>& resolution) {
  return static_cast<const TaggedResolution&>(*resolution).tag;
}

// Collects the resolutions done until 'expected' were received, or the timeout elapsed.
vector<std::shared_ptr<HostResolution>> WaitForResolved(HostResolver& resolver, std::size_t expected,
                                                        std::chrono::milliseconds timeout = 10s) {
  vector<std::shared_ptr<HostResolution>> all;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (all.size() < expected && std::chrono::steady_clock::now() < deadline) {
    if (resolver.hasResolved()) {
      all.push_back(resolver.takeResolved());
    } else {
      std::this_thread::sleep_for(1ms);
    }
  }
  return all;
}

// Tells whether 'wakeupFd' was signaled, without waiting.
bool IsSignaled(const EventFd& wakeupFd) {
  EventLoop loop(PollTimeoutPolicy{.baseTimeout = 1ms});
  loop.addOrThrow(EventLoop::EventFd{wakeupFd.fd(), EventIn});
  return !loop.poll(false).empty();
}

#if AERONET_WANT_MALLOC_OVERRIDES
// Waits until 'expected' resolutions signaled 'wakeupFd', without allocating. Tells whether they did.
bool WaitForSignals(const EventFd& wakeupFd, eventfd_t expected) {
  eventfd_t nbSignals = 0;
  pollfd pollFd{.fd = wakeupFd.fd(), .events = POLLIN, .revents = 0};  // NOLINT(misc-include-cleaner)
  while (nbSignals < expected && ::poll(&pollFd, 1, 10000) == 1) {     // NOLINT(misc-include-cleaner)
    eventfd_t nbNewSignals = 0;
    if (::eventfd_read(wakeupFd.fd(), &nbNewSignals) == 0) {
      nbSignals += nbNewSignals;
    }
  }
  return nbSignals == expected;
}
#endif

}  // namespace

TEST(HostResolverTest, ResolutionKeepsANullTerminatedHost) {
  const HostResolution resolution("example.com", 443);
  EXPECT_EQ(resolution.host(), "example.com");
  EXPECT_EQ(resolution.hostBuffer.data()[resolution.host().size()], '\0');
  EXPECT_EQ(resolution.port, 443);
  EXPECT_EQ(resolution.addresses, nullptr);
}

TEST(HostResolverTest, ResolvesHostNamesAndNotifies) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  EXPECT_FALSE(resolver.hasResolved());
  EXPECT_FALSE(IsSignaled(wakeupFd));

  resolver.resolve(MakeResolution("localhost", 1));
  // On POSIX, the getaddrinfo override fails it without querying the DNS (stalled over 10 s on a macOS CI runner).
  resolver.resolve(MakeResolution("no-such-host.example.invalid", 2));

  const auto resolved = WaitForResolved(resolver, 2);
  ASSERT_EQ(resolved.size(), 2U);
  EXPECT_TRUE(IsSignaled(wakeupFd));
  EXPECT_FALSE(resolver.hasResolved());
  for (const auto& resolution : resolved) {
    if (TagOf(resolution) == 1) {
      EXPECT_NE(resolution->addresses, nullptr);
    } else {
      // A failed resolution is reported too, without addresses.
      EXPECT_EQ(resolution->addresses, nullptr);
    }
  }
}

TEST(HostResolverTest, TakeResolvedKeepsTheNextResolutions) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  EXPECT_EQ(resolver.takeResolved(), nullptr);
  for (const uint32_t tag : {1U, 2U}) {
    resolver.resolve(MakeResolution("localhost", tag));
  }
  uint32_t tags = 0;
  for (uint32_t nbLeft = 2; nbLeft != 0; --nbLeft) {
    const auto resolved = WaitForResolved(resolver, 1);
    ASSERT_EQ(resolved.size(), 1U);
    tags += TagOf(resolved.front());
  }
  EXPECT_EQ(tags, 3U);
  EXPECT_FALSE(resolver.hasResolved());
  EXPECT_EQ(resolver.takeResolved(), nullptr);
}

#ifdef AERONET_POSIX
// The names the getaddrinfo override fails without querying the DNS.
TEST(HostResolverTest, GetAddrInfoOverrideRecognizesInvalidTldHosts) {
  EXPECT_TRUE(test::IsInvalidTldHost("invalid"));
  EXPECT_TRUE(test::IsInvalidTldHost("invalid."));
  EXPECT_TRUE(test::IsInvalidTldHost("no-such-host.example.invalid"));
  EXPECT_TRUE(test::IsInvalidTldHost("No-Such-Host.INVALID."));
  EXPECT_FALSE(test::IsInvalidTldHost(""));
  EXPECT_FALSE(test::IsInvalidTldHost("."));
  EXPECT_FALSE(test::IsInvalidTldHost("localhost"));
  EXPECT_FALSE(test::IsInvalidTldHost("notinvalid"));
  EXPECT_FALSE(test::IsInvalidTldHost("host.notinvalid"));
  EXPECT_FALSE(test::IsInvalidTldHost("host.invalid.example"));
  EXPECT_FALSE(test::IsInvalidTldHost("host.invalid.."));
}

TEST(HostResolverTest, MoreResolutionsThanThreads) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  static constexpr uint32_t kNbResolutions = (3U * HostResolver::kMaxThreads) + 1U;
  test::GetAddrInfoDelayGuard getAddrInfoDelayGuard(20);
  for (uint32_t idx = 0; idx < kNbResolutions; ++idx) {
    resolver.resolve(MakeResolution("localhost", idx));
  }
  const auto resolved = WaitForResolved(resolver, kNbResolutions);
  EXPECT_EQ(resolved.size(), kNbResolutions);
}

// An idle thread takes a single resolution of a burst: the others do not wait for it.
TEST(HostResolverTest, BurstWithAnIdleThreadRunsConcurrently) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  resolver.resolve(MakeResolution("localhost", 0));
  // Its thread is idle once the resolution is taken: it publishes it under the lock, released by its next wait.
  ASSERT_EQ(WaitForResolved(resolver, 1).size(), 1U);

  const test::GetAddrInfoHold hold;
  for (uint32_t idx = 0; idx < HostResolver::kMaxThreads; ++idx) {
    resolver.resolve(MakeResolution("localhost", idx));
  }
  EXPECT_TRUE(test::WaitForHeldGetAddrInfoCalls(HostResolver::kMaxThreads));
  test::ReleaseGetAddrInfoCalls();
  EXPECT_EQ(WaitForResolved(resolver, HostResolver::kMaxThreads).size(),
            static_cast<std::size_t>(HostResolver::kMaxThreads));
}

#ifdef AERONET_LINUX
TEST(HostResolverTest, ResolutionsWhenNoThreadCanBeStarted) {
  EventFd wakeupFd;
  HostResolver withThread(wakeupFd);
  HostResolver withoutThread(wakeupFd);
  // Started before the limit, then idle.
  withThread.resolve(MakeResolution("localhost", 0));
  ASSERT_EQ(WaitForResolved(withThread, 1).size(), 1U);
  {
    const test::NoNewThreadScope noNewThread;
    ASSERT_TRUE(noNewThread.active()) << std::strerror(errno);
    if (test::CanStartThread()) {
      GTEST_SKIP() << "privileged user: RLIMIT_NPROC does not apply";
    }
    // Failed right away, no thread can run it.
    withoutThread.resolve(MakeResolution("localhost", 0));
    const std::shared_ptr<HostResolution> failed = withoutThread.takeResolved();
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->addresses, nullptr);

    for (uint32_t idx = 0; idx < HostResolver::kMaxThreads; ++idx) {
      withThread.resolve(MakeResolution("localhost", idx));
    }
  }
  // The single thread runs them all.
  const auto resolved = WaitForResolved(withThread, HostResolver::kMaxThreads);
  EXPECT_EQ(resolved.size(), static_cast<std::size_t>(HostResolver::kMaxThreads));
  for (const auto& resolution : resolved) {
    EXPECT_NE(resolution->addresses, nullptr);
  }
}
#endif

TEST(HostResolverTest, CancelDropsQueuedResolutions) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  const test::GetAddrInfoHold hold;
  vector<std::shared_ptr<HostResolution>> pendings;
  for (uint32_t idx = 0; idx < HostResolver::kMaxThreads + 2U; ++idx) {
    pendings.push_back(MakeResolution("localhost", idx));
    resolver.resolve(pendings.back());
  }
  // The first ones are being resolved: the last two wait in the queue.
  ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(HostResolver::kMaxThreads));
  resolver.cancel(*pendings[HostResolver::kMaxThreads]);
  resolver.cancel(*pendings[HostResolver::kMaxThreads + 1U]);
  // Dropped from the queue: the resolver keeps no reference to them, so that they can never be resolved.
  EXPECT_EQ(pendings[HostResolver::kMaxThreads].use_count(), 1);
  EXPECT_EQ(pendings[HostResolver::kMaxThreads + 1U].use_count(), 1);
  // A resolution in progress is not interrupted: its thread holds it.
  resolver.cancel(*pendings.front());
  EXPECT_EQ(pendings.front().use_count(), 2);
  test::ReleaseGetAddrInfoCalls();

  const auto resolved = WaitForResolved(resolver, HostResolver::kMaxThreads);
  EXPECT_EQ(resolved.size(), static_cast<std::size_t>(HostResolver::kMaxThreads));
  for (const auto& resolution : resolved) {
    EXPECT_LT(TagOf(resolution), HostResolver::kMaxThreads);
  }
}

TEST(HostResolverTest, DestructionDoesNotWaitForResolutionsInProgress) {
  EventFd wakeupFd;
  const auto inProgress = MakeResolution("localhost", 1);
  const auto queued = MakeResolution("localhost", 2);
  const test::GetAddrInfoHold hold;
  auto resolver = std::make_unique<HostResolver>(wakeupFd);
  resolver->resolve(inProgress);
  // Queued behind the first one if a single thread was started, or resolving too: dropped either way.
  resolver->resolve(queued);
  ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(1));

  // Destroyed from another thread, so that a destruction waiting for the held resolution fails the test instead of
  // hanging it.
  std::future<void> destroyed = std::async(std::launch::async, [&resolver] { resolver.reset(); });
  EXPECT_EQ(destroyed.wait_for(5s), std::future_status::ready);
  test::ReleaseGetAddrInfoCalls();
  destroyed.get();

  // The resolutions complete after the resolver was destroyed, their threads dropping them: the event loop is not woken
  // up.
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while ((inProgress.use_count() > 1 || queued.use_count() > 1) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_EQ(inProgress.use_count(), 1);
  EXPECT_EQ(queued.use_count(), 1);
  EXPECT_FALSE(IsSignaled(wakeupFd));
}

#if AERONET_WANT_MALLOC_OVERRIDES
// The resolver threads do not allocate to publish the resolutions, however many were not taken yet.
TEST(HostResolverTest, ResolutionsArePublishedWithoutMemory) {
  EventFd wakeupFd;
  HostResolver resolver(wakeupFd);
  uint32_t nbResolutions = 0;
  // Failed by the getaddrinfo override, without allocation.
  const auto resolve = [&](uint32_t count) {
    for (; count != 0; --count) {
      resolver.resolve(MakeResolution("no-such-host.invalid", nbResolutions++));
    }
  };
  {
    const test::GetAddrInfoHold hold;
    resolve(HostResolver::kMaxThreads);
    ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(HostResolver::kMaxThreads));
  }
  ASSERT_TRUE(WaitForSignals(wakeupFd, HostResolver::kMaxThreads));

  // Next to these ones, not taken: as many in progress, and others queued.
  const test::GetAddrInfoHold hold;
  resolve(HostResolver::kMaxThreads);
  ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(HostResolver::kMaxThreads));
  resolve(2U * HostResolver::kMaxThreads);
  bool published;
  {
    const test::FailAllAllocationsGuard failAllAllocations;
    test::ReleaseGetAddrInfoCalls();
    published = WaitForSignals(wakeupFd, eventfd_t{3} * HostResolver::kMaxThreads);
  }
  EXPECT_TRUE(published);
  for (; nbResolutions != 0; --nbResolutions) {
    EXPECT_NE(resolver.takeResolved(), nullptr);
  }
  EXPECT_FALSE(resolver.hasResolved());
}
#endif
#endif

}  // namespace aeronet::internal
