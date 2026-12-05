#include "aeronet/thread-pool.hpp"

#include <algorithm>
#include <cassert>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/log.hpp"
#include "aeronet/thread-pool-config.hpp"
#include "aeronet/thread-pool-task.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

namespace {

// Longest idle wait of a thread: 100 years, never reached. libstdc++ on a libc without pthread_cond_clockwait (musl,
// glibc < 2.30) adds the time left to system_clock::now(), whose nanoseconds end in 2262: a longer wait (up to
// milliseconds::max()) overflows, pthread_cond_timedwait fails at once without releasing the mutex, and the thread
// spins on it forever.
constexpr std::chrono::milliseconds kMaxIdleWait = std::chrono::hours{24 * 365 * 100};

}  // namespace

void ThreadPoolConfig::validate() const {
  if (maxThreads == 0) {
    throw std::invalid_argument("threadPool.maxThreads must be positive");
  }
  if (idleThreadTimeout < std::chrono::milliseconds{0}) {
    throw std::invalid_argument("threadPool.idleThreadTimeout cannot be negative");
  }
}

ThreadPool::~ThreadPool() {
  std::unique_lock lock(_mutex);
  _stopping = true;
  _cv.notify_all();
  // The threads run the queued tasks before they stop: a pool with queued tasks always has a thread.
  _cv.wait(lock, [this] { return _nbThreads == 0; });
  assert(_pHead == nullptr);
}

ThreadPool::SubmitStatus ThreadPool::submit(ThreadPoolTask& task) noexcept {
  bool notifyIdleThread;
  {
    std::scoped_lock lock(_mutex);
    assert(!_stopping);
    // Each idle thread takes one of the queued tasks: this one has an idle thread if fewer tasks are queued.
    notifyIdleThread = _nbQueued < _nbIdle;
    if (!notifyIdleThread && (_nbThreads >= _config.maxThreads || !startThread())) {
      if (_nbThreads == 0) {
        return SubmitStatus::NoThread;
      }
      // The tasks queued beyond the idle threads wait for a busy one.
      if (_nbQueued - _nbIdle >= _config.maxQueuedTasks) {
        return SubmitStatus::QueueFull;
      }
    }
    task.pNext = nullptr;
    if (_pTail == nullptr) {
      _pHead = &task;
    } else {
      _pTail->pNext = &task;
    }
    _pTail = &task;
    ++_nbQueued;
  }
  // Once the lock is released: the woken thread does not wait for it, and the submitter does not have to wake it again
  // when releasing it.
  if (notifyIdleThread) {
    _cv.notify_one();
  }
  return SubmitStatus::Queued;
}

void ThreadPool::setConfig(const ThreadPoolConfig& config) noexcept {
  bool tooManyThreads;
  {
    std::scoped_lock lock(_mutex);
    _config = config;
    tooManyThreads = _nbThreads > _config.maxThreads;
  }
  if (tooManyThreads) {
    // The idle threads beyond the new maximum stop.
    _cv.notify_all();
  }
}

bool ThreadPool::startThread() noexcept {
  try {
    // Detached: a thread stopping on its own once idle cannot be joined by another one. The destructor waits for all of
    // them to stop instead (_nbThreads).
    std::thread([this] { runThread(); }).detach();
  } catch (const std::exception& ex) {
    log::error("Cannot start a thread of the thread pool ({} running): {}", _nbThreads, ex.what());
    return false;
  }
  ++_nbThreads;
  ++_nbIdle;
  return true;
}

void ThreadPool::runThread() noexcept {
  std::unique_lock lock(_mutex);
  const auto shouldWakeUp = [this] { return _pHead != nullptr || _stopping || _nbThreads > _config.maxThreads; };
  while (true) {
    if (_nbThreads > _config.maxThreads) {
      // Beyond a lowered maximum, also with queued tasks: the remaining threads (at least one) take them.
      break;
    }
    if (_pHead != nullptr) {
      ThreadPoolTask& task = *_pHead;
      _pHead = task.pNext;
      if (_pHead == nullptr) {
        _pTail = nullptr;
      }
      --_nbQueued;
      --_nbIdle;
      lock.unlock();
      task.pRun(task);
      lock.lock();
      ++_nbIdle;
      continue;
    }
    if (_stopping) {
      break;
    }
    if (!_cv.wait_until(lock, SteadyClock::now() + std::min(_config.idleThreadTimeout, kMaxIdleWait), shouldWakeUp)) {
      // Idle for idleThreadTimeout.
      break;
    }
  }
  --_nbIdle;
  --_nbThreads;
  if (_nbThreads == 0 && _stopping) {
    // Under the lock: the destructor cannot return before this thread releases it, its last access to the pool.
    _cv.notify_all();
  }
}

}  // namespace aeronet
