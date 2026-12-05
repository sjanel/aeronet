#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "aeronet/thread-pool-config.hpp"
#include "aeronet/thread-pool-task.hpp"

namespace aeronet {

// Runs tasks on background threads, started on demand up to a maximum and stopped once idle (see ThreadPoolConfig).
// Tasks run in submission order. A thread is started by the submission finding no idle one: it inherits the signal mask
// of the submitting thread. Submission allocates nothing (the tasks are intrusive), and is thread-safe.
class ThreadPool {
 public:
  enum class SubmitStatus : uint8_t {
    Queued,     // the pool runs the task
    QueueFull,  // all the threads are busy and maxQueuedTasks tasks wait for them already
    NoThread,   // the pool has no thread, and cannot start one (system limits)
  };

  explicit ThreadPool(const ThreadPoolConfig& config) noexcept : _config(config) {}

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool(ThreadPool&&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;
  ThreadPool& operator=(ThreadPool&&) = delete;

  // Runs the tasks still queued, then waits for all the threads to stop.
  ~ThreadPool();

  // Queues 'task', run by a thread of the pool once the tasks queued before it started. The pool keeps the task only
  // when it returns Queued.
  [[nodiscard]] SubmitStatus submit(ThreadPoolTask& task) noexcept;

  // Applies a new configuration: a lower maxThreads stops the threads beyond it once their task completes, the queued
  // tasks waiting for the remaining ones. A new idleThreadTimeout applies from their next wait.
  void setConfig(const ThreadPoolConfig& config) noexcept;

 private:
  void runThread() noexcept;

  // Under the lock. Returns false if no thread could be started.
  [[nodiscard]] bool startThread() noexcept;

  std::mutex _mutex;
  // Notified for the threads when a task is queued, and for the destructor when the last thread stops.
  std::condition_variable _cv;
  ThreadPoolTask* _pHead{nullptr};
  ThreadPoolTask* _pTail{nullptr};
  ThreadPoolConfig _config;
  uint32_t _nbQueued{0};
  uint16_t _nbThreads{0};
  // The threads that will take a queued task without finishing a running one first: waiting for one, or just started.
  uint16_t _nbIdle{0};
  bool _stopping{false};
};

}  // namespace aeronet
