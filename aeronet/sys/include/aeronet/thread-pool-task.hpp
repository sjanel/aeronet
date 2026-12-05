#pragma once

namespace aeronet {

// A unit of work of a ThreadPool. Intrusive: the pool queues the task itself, without allocating anything. Its owner
// keeps it alive and at the same address from its submission until its run function starts, typically as a base of a
// larger object holding the work and its result.
struct ThreadPoolTask {
  // Runs the task on a thread of the pool. The pool no longer uses the task once it is called: it may destroy the task.
  void (*pRun)(ThreadPoolTask& task) noexcept;
  // Next task of the queue of the pool.
  ThreadPoolTask* pNext{nullptr};
};

}  // namespace aeronet
