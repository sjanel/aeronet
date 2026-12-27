#include "aeronet/thread-pool.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/thread-pool-config.hpp"
#include "aeronet/thread-pool-task.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_LINUX
#include "aeronet/no-new-thread-scope.hpp"
#endif

namespace aeronet {

namespace {

using std::chrono::milliseconds;

constexpr auto kTimeout = std::chrono::seconds{5};

// Whether 'predicate' becomes true within kTimeout.
bool WaitFor(const std::function<bool()>& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + kTimeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(milliseconds{1});
  }
  return true;
}

// A task running a function, then raising its done flag. Declared before the pool running it, so that it outlives the
// threads of the pool.
struct FunctionTask : ThreadPoolTask {
  explicit FunctionTask(std::function<void()> func = {}) : ThreadPoolTask{&Run}, fn(std::move(func)) {}

  static void Run(ThreadPoolTask& task) noexcept {
    auto& self = static_cast<FunctionTask&>(task);
    if (self.fn) {
      self.fn();
    }
    self.done.store(true, std::memory_order_release);
  }

  [[nodiscard]] bool isDone() const noexcept { return done.load(std::memory_order_acquire); }

  std::function<void()> fn;
  std::atomic<bool> done{false};
};

// Blocks the tasks waiting on it until it is opened.
class Gate {
 public:
  void wait() const {
    while (!_open.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(milliseconds{1});
    }
  }

  void open() noexcept { _open.store(true, std::memory_order_release); }

 private:
  std::atomic<bool> _open{false};
};

// The threads that ran a task calling TrackThread() with these counts, and the ones that stopped since. Declared before
// the pool: a thread counts its stop at its exit, which may follow the return of the destructor of the pool, so the
// destructor of the counts waits for it.
struct ThreadCounts {
  ThreadCounts() noexcept = default;

  ThreadCounts(const ThreadCounts&) = delete;
  ThreadCounts(ThreadCounts&&) = delete;
  ThreadCounts& operator=(const ThreadCounts&) = delete;
  ThreadCounts& operator=(ThreadCounts&&) = delete;

  ~ThreadCounts() {
    EXPECT_TRUE(
        WaitFor([this] { return stopped.load(std::memory_order_acquire) == started.load(std::memory_order_acquire); }));
  }

  std::atomic<int> started{0};
  std::atomic<int> stopped{0};
};

class ThreadTracker {
 public:
  explicit ThreadTracker(ThreadCounts& counts) noexcept : _pCounts(&counts) {
    _pCounts->started.fetch_add(1, std::memory_order_acq_rel);
  }

  ThreadTracker(const ThreadTracker&) = delete;
  ThreadTracker(ThreadTracker&&) = delete;
  ThreadTracker& operator=(const ThreadTracker&) = delete;
  ThreadTracker& operator=(ThreadTracker&&) = delete;

  // At the exit of the thread, after all its accesses to the pool: the last access to the counts.
  ~ThreadTracker() { _pCounts->stopped.fetch_add(1, std::memory_order_acq_rel); }

 private:
  ThreadCounts* _pCounts;
};

// Counts the thread running it in 'counts', once.
void TrackThread(ThreadCounts& counts) { thread_local const ThreadTracker tracker(counts); }

ThreadPoolConfig MakeConfig(uint16_t maxThreads, uint32_t maxQueuedTasks = std::numeric_limits<uint32_t>::max(),
                            milliseconds idleThreadTimeout = milliseconds::max()) {
  return {
      .idleThreadTimeout = idleThreadTimeout,
      .maxQueuedTasks = maxQueuedTasks,
      .maxThreads = maxThreads,
  };
}

}  // namespace

TEST(ThreadPoolTaskQueueTest, TasksAreRemovedInOrderAndCanBeQueuedAgain) {
  FunctionTask tasks[3];
  ThreadPoolTaskQueue queue;
  EXPECT_TRUE(queue.empty());
  for (int round = 0; round < 2; ++round) {
    queue.push(tasks[0]);
    queue.push(tasks[1]);
    EXPECT_EQ(&queue.pop(), tasks);
    queue.push(tasks[2]);
    queue.push(tasks[0]);
    EXPECT_EQ(&queue.pop(), tasks + 1);
    EXPECT_EQ(&queue.pop(), tasks + 2);
    EXPECT_FALSE(queue.empty());
    EXPECT_EQ(&queue.pop(), tasks);
    EXPECT_TRUE(queue.empty());
  }
}

TEST(ThreadPoolConfig, Validate) {
  EXPECT_NO_THROW(ThreadPoolConfig{}.validate());
  EXPECT_NO_THROW(MakeConfig(1, 0, milliseconds{0}).validate());
  EXPECT_THROW(MakeConfig(0).validate(), std::invalid_argument);
  EXPECT_THROW(MakeConfig(1, 0, milliseconds{-1}).validate(), std::invalid_argument);
}

TEST(ThreadPool, RunsTheTasksInSubmissionOrder) {
  Gate gate;
  std::mutex mutex;
  vector<uint32_t> order;
  FunctionTask blocker([&gate] { gate.wait(); });
  static constexpr uint32_t kTasks = 5;
  vector<std::unique_ptr<FunctionTask>> tasks;
  tasks.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < 5; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&mutex, &order, taskNb] {
      std::scoped_lock lock(mutex);
      order.push_back(taskNb);
    }));
  }
  ThreadPool pool(MakeConfig(1));

  ASSERT_EQ(pool.submit(blocker), ThreadPool::SubmitStatus::Queued);
  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  gate.open();
  ASSERT_TRUE(WaitFor([&tasks] { return tasks.back()->isDone(); }));

  std::scoped_lock lock(mutex);
  EXPECT_EQ(order, (vector<uint32_t>{0, 1, 2, 3, 4}));
}

TEST(ThreadPool, ReusesItsThreads) {
  ThreadCounts counts;
  static constexpr uint32_t kTasks = 50;
  vector<std::unique_ptr<FunctionTask>> tasks;
  tasks.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&counts] { TrackThread(counts); }));
  }
  ThreadPool pool(MakeConfig(2));

  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
    ASSERT_TRUE(WaitFor([&task] { return task->isDone(); }));
  }
  // The task submitted right after the previous one completed may find its thread not idle yet: a second thread.
  EXPECT_GE(counts.started.load(std::memory_order_acquire), 1);
  EXPECT_LE(counts.started.load(std::memory_order_acquire), 2);
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 0);
}

TEST(ThreadPool, RunsAtMostMaxThreadsTasksAtOnce) {
  Gate gate;
  std::atomic<int> running{0};
  std::atomic<int> maxRunning{0};
  vector<std::unique_ptr<FunctionTask>> tasks;

  static constexpr uint32_t kTasks = 6;
  tasks.reserve(kTasks);

  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&] {
      const int nowRunning = running.fetch_add(1, std::memory_order_acq_rel) + 1;
      int previousMax = maxRunning.load(std::memory_order_acquire);
      while (previousMax < nowRunning && !maxRunning.compare_exchange_weak(previousMax, nowRunning)) {
      }
      gate.wait();
      running.fetch_sub(1, std::memory_order_acq_rel);
    }));
  }
  ThreadPool pool(MakeConfig(2));

  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  ASSERT_TRUE(WaitFor([&running] { return running.load(std::memory_order_acquire) == 2; }));
  // Time for more tasks to start, if the pool did not cap its threads.
  std::this_thread::sleep_for(milliseconds{20});
  EXPECT_EQ(running.load(std::memory_order_acquire), 2);

  gate.open();
  ASSERT_TRUE(
      WaitFor([&tasks] { return std::ranges::all_of(tasks, [](const auto& task) { return task->isDone(); }); }));
  EXPECT_EQ(maxRunning.load(std::memory_order_acquire), 2);
}

TEST(ThreadPool, RejectsTheTasksBeyondMaxQueuedTasks) {
  Gate gate;
  std::atomic<bool> started{false};
  FunctionTask running([&] {
    started.store(true, std::memory_order_release);
    gate.wait();
  });
  FunctionTask queued;
  FunctionTask rejected;
  ThreadPool pool(MakeConfig(1, 1));

  ASSERT_EQ(pool.submit(running), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&started] { return started.load(std::memory_order_acquire); }));
  ASSERT_EQ(pool.submit(queued), ThreadPool::SubmitStatus::Queued);
  EXPECT_EQ(pool.submit(rejected), ThreadPool::SubmitStatus::QueueFull);

  gate.open();
  ASSERT_TRUE(WaitFor([&queued] { return queued.isDone(); }));
  // The queue is empty again.
  ASSERT_EQ(pool.submit(rejected), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&rejected] { return rejected.isDone(); }));
  EXPECT_TRUE(running.isDone());
}

TEST(ThreadPool, TasksTakenByNewThreadsDoNotWait) {
  // Each task starts a thread: none of them waits, whatever maxQueuedTasks.
  static constexpr uint32_t kTasks = 3;
  vector<std::unique_ptr<FunctionTask>> tasks;
  tasks.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>());
  }
  ThreadPool pool(MakeConfig(3, 0));

  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  ASSERT_TRUE(
      WaitFor([&tasks] { return std::ranges::all_of(tasks, [](const auto& task) { return task->isDone(); }); }));
}

TEST(ThreadPool, MaxQueuedTasksZeroAcceptsOnlyTheTasksAThreadTakesRightAway) {
  Gate gate;
  FunctionTask running([&gate] { gate.wait(); });
  FunctionTask other;
  ThreadPool pool(MakeConfig(1, 0));

  ASSERT_EQ(pool.submit(running), ThreadPool::SubmitStatus::Queued);
  EXPECT_EQ(pool.submit(other), ThreadPool::SubmitStatus::QueueFull);

  gate.open();
  ASSERT_TRUE(WaitFor([&running] { return running.isDone(); }));
  // Accepted once its thread waits for a task.
  ASSERT_TRUE(WaitFor([&] { return pool.submit(other) == ThreadPool::SubmitStatus::Queued; }));
  ASSERT_TRUE(WaitFor([&other] { return other.isDone(); }));
}

TEST(ThreadPool, StopsItsIdleThreads) {
  ThreadCounts counts;
  FunctionTask first([&counts] { TrackThread(counts); });
  FunctionTask second([&counts] { TrackThread(counts); });
  ThreadPool pool(MakeConfig(1, std::numeric_limits<uint32_t>::max(), milliseconds{1}));

  ASSERT_EQ(pool.submit(first), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&counts] { return counts.stopped.load(std::memory_order_acquire) == 1; }));

  // A new thread runs the next task.
  ASSERT_EQ(pool.submit(second), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&second] { return second.isDone(); }));
  EXPECT_EQ(counts.started.load(std::memory_order_acquire), 2);
}

TEST(ThreadPool, ZeroIdleThreadTimeoutStopsTheThreadsOnceTheQueueIsEmpty) {
  ThreadCounts counts;
  FunctionTask task([&counts] { TrackThread(counts); });
  ThreadPool pool(MakeConfig(1, std::numeric_limits<uint32_t>::max(), milliseconds{0}));

  ASSERT_EQ(pool.submit(task), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&counts] { return counts.stopped.load(std::memory_order_acquire) == 1; }));
}

TEST(ThreadPool, HugeIdleThreadTimeoutKeepsTheIdleThreads) {
  ThreadCounts counts;
  FunctionTask first([&counts] { TrackThread(counts); });
  FunctionTask second([&counts] { TrackThread(counts); });
  // Within the range of steady_clock, beyond the one of system_clock once added to its current time: libstdc++ without
  // pthread_cond_clockwait (musl) waits on system_clock. The other tests use milliseconds::max().
  ThreadPool pool(MakeConfig(1, std::numeric_limits<uint32_t>::max(), std::chrono::hours{24 * 365 * 250}));

  ASSERT_EQ(pool.submit(first), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&first] { return first.isDone(); }));
  // Lets the thread reach its idle wait.
  std::this_thread::sleep_for(milliseconds{10});

  ASSERT_EQ(pool.submit(second), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&second] { return second.isDone(); }));
  EXPECT_EQ(counts.started.load(std::memory_order_acquire), 1);
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 0);
}

TEST(ThreadPool, DestructorStopsTheIdleThreads) {
  ThreadCounts counts;
  FunctionTask task([&counts] { TrackThread(counts); });
  auto pool = std::make_unique<ThreadPool>(MakeConfig(4));

  ASSERT_EQ(pool->submit(task), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&task] { return task.isDone(); }));
  // milliseconds::max(): idle threads never stop on their own.
  std::this_thread::sleep_for(milliseconds{20});
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 0);

  pool.reset();
  // Its thread stopped before the destructor returned (it waits for them, they do not join), the exit of the thread
  // (its thread_local destructors) can follow.
  ASSERT_TRUE(WaitFor([&counts] { return counts.stopped.load(std::memory_order_acquire) == 1; }));
}

TEST(ThreadPool, DestructorRunsTheQueuedTasks) {
  Gate gate;
  std::atomic<bool> started{false};
  FunctionTask running([&] {
    started.store(true, std::memory_order_release);
    gate.wait();
  });
  static constexpr uint32_t kTasks = 3;
  vector<std::unique_ptr<FunctionTask>> queued;
  queued.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    queued.push_back(std::make_unique<FunctionTask>());
  }
  auto pool = std::make_unique<ThreadPool>(MakeConfig(1));

  ASSERT_EQ(pool->submit(running), ThreadPool::SubmitStatus::Queued);
  for (auto& task : queued) {
    ASSERT_EQ(pool->submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  ASSERT_TRUE(WaitFor([&started] { return started.load(std::memory_order_acquire); }));

  std::jthread opener([&gate] {
    std::this_thread::sleep_for(milliseconds{20});
    gate.open();
  });
  pool.reset();

  EXPECT_TRUE(running.isDone());
  EXPECT_TRUE(std::ranges::all_of(queued, [](const auto& task) { return task->isDone(); }));
}

TEST(ThreadPool, LowerMaxThreadsStopsTheBusyThreadsBeyondItBeforeTheQueuedTasks) {
  ThreadCounts counts;
  Gate gate;
  std::atomic<int> running{0};
  std::atomic<int> queuedRunning{0};
  std::atomic<int> maxQueuedRunning{0};
  static constexpr uint32_t kTasks = 3;
  vector<std::unique_ptr<FunctionTask>> tasks;
  tasks.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&] {
      TrackThread(counts);
      running.fetch_add(1, std::memory_order_acq_rel);
      gate.wait();
    }));
  }
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&] {
      const int nbRunning = queuedRunning.fetch_add(1, std::memory_order_acq_rel) + 1;
      int maxRunning = maxQueuedRunning.load(std::memory_order_acquire);
      while (nbRunning > maxRunning && !maxQueuedRunning.compare_exchange_weak(maxRunning, nbRunning)) {
      }
      // Long enough for the other threads to take a queued task too, if they did.
      std::this_thread::sleep_for(milliseconds{10});
      queuedRunning.fetch_sub(1, std::memory_order_acq_rel);
    }));
  }
  ThreadPool pool(MakeConfig(3));

  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  ASSERT_TRUE(WaitFor([&running] { return running.load(std::memory_order_acquire) == 3; }));

  // Busy: they stop once their task completed, leaving the queued ones to the remaining thread.
  pool.setConfig(MakeConfig(1));
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 0);
  gate.open();
  ASSERT_TRUE(
      WaitFor([&tasks] { return std::ranges::all_of(tasks, [](const auto& task) { return task->isDone(); }); }));
  EXPECT_EQ(maxQueuedRunning.load(std::memory_order_acquire), 1);
  ASSERT_TRUE(WaitFor([&counts] { return counts.stopped.load(std::memory_order_acquire) == 2; }));
  std::this_thread::sleep_for(milliseconds{20});
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 2);
  EXPECT_EQ(counts.started.load(std::memory_order_acquire), 3);
}

TEST(ThreadPool, LowerMaxThreadsStopsTheIdleThreadsBeyondIt) {
  ThreadCounts counts;
  Gate gate;
  std::atomic<int> running{0};
  vector<std::unique_ptr<FunctionTask>> tasks;
  static constexpr uint32_t kTasks = 2;
  tasks.reserve(kTasks);
  for (uint32_t taskNb = 0; taskNb < kTasks; ++taskNb) {
    tasks.push_back(std::make_unique<FunctionTask>([&] {
      TrackThread(counts);
      running.fetch_add(1, std::memory_order_acq_rel);
      gate.wait();
    }));
  }
  ThreadPool pool(MakeConfig(2));

  for (auto& task : tasks) {
    ASSERT_EQ(pool.submit(*task), ThreadPool::SubmitStatus::Queued);
  }
  ASSERT_TRUE(WaitFor([&running] { return running.load(std::memory_order_acquire) == 2; }));
  gate.open();
  ASSERT_TRUE(
      WaitFor([&tasks] { return std::ranges::all_of(tasks, [](const auto& task) { return task->isDone(); }); }));

  // Keeping the maximum stops no thread.
  pool.setConfig(MakeConfig(2, 10));
  pool.setConfig(MakeConfig(1));
  ASSERT_TRUE(WaitFor([&counts] { return counts.stopped.load(std::memory_order_acquire) == 1; }));
  std::this_thread::sleep_for(milliseconds{20});
  EXPECT_EQ(counts.stopped.load(std::memory_order_acquire), 1);
}

#ifdef AERONET_LINUX
TEST(ThreadPool, NoThreadWhenNoneCanBeStarted) {
  Gate gate;
  std::atomic<bool> started{false};
  FunctionTask running([&] {
    started.store(true, std::memory_order_release);
    gate.wait();
  });
  FunctionTask waiting;
  FunctionTask rejected;
  ThreadPool withThread(MakeConfig(2));
  ThreadPool withoutThread(MakeConfig(2));

  // Started before the limit (ThreadSanitizer starts its background thread along with it).
  ASSERT_EQ(withThread.submit(running), ThreadPool::SubmitStatus::Queued);
  ASSERT_TRUE(WaitFor([&started] { return started.load(std::memory_order_acquire); }));
  {
    const test::NoNewThreadScope noNewThread;
    ASSERT_TRUE(noNewThread.active()) << std::strerror(errno);
    if (test::CanStartThread()) {
      gate.open();
      GTEST_SKIP() << "privileged user: RLIMIT_NPROC does not apply";
    }

    EXPECT_EQ(withoutThread.submit(rejected), ThreadPool::SubmitStatus::NoThread);
    // A pool with a thread queues the task for it.
    EXPECT_EQ(withThread.submit(waiting), ThreadPool::SubmitStatus::Queued);
  }
  gate.open();
  ASSERT_TRUE(WaitFor([&waiting] { return waiting.isDone(); }));
  EXPECT_FALSE(rejected.isDone());
}
#endif

}  // namespace aeronet
