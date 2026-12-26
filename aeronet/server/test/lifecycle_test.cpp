#include "aeronet/internal/lifecycle.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"

namespace aeronet::internal {

TEST(LifecycleTest, MoveConstructorCopiesState) {
  Lifecycle original;
  original.enterStarting();
  original.enterRunning();
  original.shrinkDeadline(std::chrono::steady_clock::now() + std::chrono::seconds(10));

  Lifecycle moved(std::move(original));

  EXPECT_EQ(moved.state.load(), Lifecycle::State::Running);
  EXPECT_TRUE(moved.hasDeadline());
}

TEST(LifecycleTest, MoveAssignmentCopiesState) {
  Lifecycle original;
  original.enterStarting();
  original.enterRunning();
  original.shrinkDeadline(std::chrono::steady_clock::now() + std::chrono::seconds(10));

  Lifecycle moved;
  moved = std::move(original);

  EXPECT_EQ(moved.state.load(), Lifecycle::State::Running);
  EXPECT_TRUE(moved.hasDeadline());
}

TEST(LifecycleTest, ResetClearsState) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();
  lifecycle.enterRunning();
  lifecycle.shrinkDeadline(std::chrono::steady_clock::now() + std::chrono::seconds(10));

  lifecycle.reset();

  EXPECT_EQ(lifecycle.state.load(), Lifecycle::State::Idle);
  EXPECT_FALSE(lifecycle.hasDeadline());
  EXPECT_FALSE(lifecycle.started());
  EXPECT_FALSE(lifecycle.ready());
}

TEST(LifecycleTest, WaitWhileStartingReturnsNonStartingStatesImmediately) {
  Lifecycle lifecycle;

  EXPECT_EQ(lifecycle.waitWhileStarting(), Lifecycle::State::Idle);
  lifecycle.enterStarting();
  lifecycle.enterRunning();
  EXPECT_EQ(lifecycle.waitWhileStarting(), Lifecycle::State::Running);
  EXPECT_TRUE(lifecycle.enterDraining());
  EXPECT_EQ(lifecycle.waitWhileStarting(), Lifecycle::State::Draining);

  EXPECT_EQ(lifecycle.exchangeStopping(), Lifecycle::State::Draining);
  EXPECT_EQ(lifecycle.waitWhileStarting(), Lifecycle::State::Stopping);

  EXPECT_THROW(lifecycle.enterRunning(), std::logic_error);
}

TEST(LifecycleTest, WaitWhileStartingWaitsForStartupCompletion) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();

  // Simulates the worker thread finishing prepareRun() concurrently with a drain request issued right after start():
  // whichever order these two threads interleave in, waitWhileStarting() must observe Running - never Starting.
  std::jthread completer([&lifecycle] {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    lifecycle.enterRunning();
  });

  EXPECT_EQ(lifecycle.waitWhileStarting(), Lifecycle::State::Running);
}

TEST(LifecycleTest, StartingStateIsActiveButNotReady) {
  Lifecycle lifecycle;

  lifecycle.enterStarting();
  EXPECT_THROW(lifecycle.enterStarting(), std::logic_error);
  EXPECT_TRUE(lifecycle.isActive());
  EXPECT_TRUE(lifecycle.isStarting());
  EXPECT_FALSE(lifecycle.isRunning());
  EXPECT_FALSE(lifecycle.started());
  EXPECT_FALSE(lifecycle.ready());
}

TEST(LifecycleTest, SelfMoveAssignmentIsNoop) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();
  lifecycle.enterRunning();
  lifecycle.shrinkDeadline(std::chrono::steady_clock::now() + std::chrono::seconds(10));

  auto& self = lifecycle;

  lifecycle = std::move(self);

  EXPECT_EQ(lifecycle.state.load(), Lifecycle::State::Running);
  EXPECT_TRUE(lifecycle.hasDeadline());
  EXPECT_TRUE(lifecycle.started());
  EXPECT_TRUE(lifecycle.ready());
}

TEST(LifecycleTest, LoopIsHealthyUntilItsHeartbeatIsStale) {
  Lifecycle lifecycle;
  EXPECT_TRUE(lifecycle.loopHealthy(1000, 10)) << "no heartbeat yet";
  lifecycle.lastLoopNs.store(1000);
  EXPECT_TRUE(lifecycle.loopHealthy(1010, 10));
  EXPECT_FALSE(lifecycle.loopHealthy(1011, 10));
}

TEST(LifecycleTest, ShrinkDeadlineSetsDeadline) {
  Lifecycle lifecycle;
  EXPECT_FALSE(lifecycle.hasDeadline());

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  lifecycle.shrinkDeadline(deadline);

  EXPECT_TRUE(lifecycle.hasDeadline());
  EXPECT_EQ(lifecycle.deadline(), deadline);
  EXPECT_FALSE(lifecycle.drainDeadlineReached(deadline - std::chrono::nanoseconds(1)));
  EXPECT_TRUE(lifecycle.drainDeadlineReached(deadline));
}

TEST(LifecycleTest, ShrinkDeadlineUpdatesDeadline) {
  Lifecycle lifecycle;
  lifecycle.shrinkDeadline(std::chrono::steady_clock::now() + std::chrono::seconds(10));

  auto newDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  lifecycle.shrinkDeadline(newDeadline);

  EXPECT_EQ(lifecycle.deadline(), newDeadline);
}

TEST(LifecycleTest, ShrinkDeadlineDoesNotUpdateIfLater) {
  Lifecycle lifecycle;
  auto originalDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  lifecycle.shrinkDeadline(originalDeadline);

  auto laterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  lifecycle.shrinkDeadline(laterDeadline);

  EXPECT_EQ(lifecycle.deadline(), originalDeadline);
}

TEST(LifecycleTest, EnterDrainingOnlyFromRunning) {
  Lifecycle lifecycle;
  EXPECT_FALSE(lifecycle.enterDraining());  // Idle
  EXPECT_TRUE(lifecycle.isIdle());

  lifecycle.enterStarting();
  lifecycle.enterRunning();
  EXPECT_TRUE(lifecycle.enterDraining());
  EXPECT_TRUE(lifecycle.isDraining());
  EXPECT_FALSE(lifecycle.enterDraining());  // already draining
  EXPECT_TRUE(lifecycle.isDraining());
}

TEST(LifecycleTest, EnterDrainingDoesNotOverrideStopping) {
  // A beginDrain() that observed Running, racing with a stop() that won: the stop must not be turned into a drain.
  Lifecycle lifecycle;
  lifecycle.enterStarting();
  lifecycle.enterRunning();
  EXPECT_EQ(lifecycle.exchangeStopping(), Lifecycle::State::Running);

  EXPECT_FALSE(lifecycle.enterDraining());
  EXPECT_TRUE(lifecycle.isStopping());
}

TEST(LifecycleTest, EnterRunningClearsDeadlineOfPreviousRun) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();
  // Stale deadline, e.g. set by a beginDrain() racing with the end of the previous run.
  lifecycle.shrinkDeadline(std::chrono::steady_clock::now());
  lifecycle.enterRunning();

  EXPECT_FALSE(lifecycle.hasDeadline());
}

TEST(LifecycleTest, StopWaitsForStartingThenTransitionsFromRunning) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();

  // Simulates the worker thread finishing prepareRun() concurrently with exchangeStopping()'s wait.
  // Whichever order these two threads interleave in, exchangeStopping() must observe Running -
  // never Starting - and transition it to Stopping.
  std::jthread completer([&lifecycle] { lifecycle.enterRunning(); });

  EXPECT_EQ(lifecycle.exchangeStopping(), Lifecycle::State::Running);
  EXPECT_TRUE(lifecycle.isStopping());
}

TEST(LifecycleTest, StopWaitsForStartingThenReturnsIdleOnFailedStartup) {
  Lifecycle lifecycle;
  lifecycle.enterStarting();

  // Simulates prepareRun() throwing (e.g. bind failure) and SingleHttpServer::enterIdle() unwinding to Idle.
  std::jthread completer([&lifecycle] { lifecycle.reset(); });

  EXPECT_EQ(lifecycle.exchangeStopping(), Lifecycle::State::Idle);
  EXPECT_FALSE(lifecycle.isStopping());  // Idle case: exchangeStopping() must not stomp it to Stopping.
}

}  // namespace aeronet::internal