#pragma once

#include <cassert>

namespace aeronet {

// A unit of work of a ThreadPool. Intrusive: the pool queues the task itself, without allocating anything. Its owner
// keeps it alive and at the same address from its submission until its run function starts, typically as a base of a
// larger object holding the work and its result.
struct ThreadPoolTask {
  // Runs the task on a thread of the pool. The pool no longer uses the task once it is called: it may destroy the task.
  void (*pRun)(ThreadPoolTask& task) noexcept;
  // Next task of its ThreadPoolTaskQueue: the one of the pool, then possibly another one once the task runs.
  ThreadPoolTask* pNext{nullptr};
};

// A FIFO queue of tasks, linked by their pNext: queuing one allocates nothing and cannot fail. A queued task stays
// alive at the same address. Not thread-safe.
class ThreadPoolTaskQueue {
 public:
  [[nodiscard]] bool empty() const noexcept { return _pHead == nullptr; }

  void push(ThreadPoolTask& task) noexcept {
    task.pNext = nullptr;
    if (_pHead == nullptr) {
      _pHead = &task;
    } else {
      _pTail->pNext = &task;
    }
    _pTail = &task;
  }

  // Removes and returns the first task of the queue, which must not be empty.
  ThreadPoolTask& pop() noexcept {
    assert(!empty());
    ThreadPoolTask& task = *_pHead;
    _pHead = task.pNext;
    return task;
  }

 private:
  ThreadPoolTask* _pHead{nullptr};
  // Only valid when not empty.
  ThreadPoolTask* _pTail{nullptr};
};

}  // namespace aeronet
