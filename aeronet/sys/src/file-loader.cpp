#include "aeronet/file-loader.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "aeronet/event-fd.hpp"
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file.hpp"
#include "aeronet/thread-pool-task.hpp"
#include "aeronet/thread-pool.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::internal {

struct FileLoader::Load : ThreadPoolTask {
  FileLoader& loader;
  File file;
  std::size_t length;
  Requester requester;
};

FileLoader::LoadedList::~LoadedList() {
  for (ThreadPoolTask* pTask = pHead.load(std::memory_order_acquire); pTask != nullptr;) {
    const std::unique_ptr<Load> pLoad(static_cast<Load*>(pTask));
    pTask = pTask->pNext;
  }
}

FileLoader::FileLoader(const EventFd& wakeupFd, uint16_t maxThreads) noexcept
    : _wakeupFd(wakeupFd), _threads(MakeThreadPoolConfig(maxThreads)) {}

bool FileLoader::load(const File& file, std::size_t length, Requester requester) {
  auto pLoad = std::make_unique<Load>(ThreadPoolTask{&FileLoader::Run}, *this, file,
                                      std::min(length, FileLoadProgress::kRegionSize), requester);
  if (!pLoad->file) [[unlikely]] {
    return false;
  }
  // Once queued, owned by the pool, then by the list of the loads done.
  Load* pQueued = pLoad.release();
  if (_threads.submit(*pQueued) != ThreadPool::SubmitStatus::Queued) [[unlikely]] {
    pLoad.reset(pQueued);
    return false;
  }
  return true;
}

void FileLoader::Run(ThreadPoolTask& task) noexcept {
  const Load& load = static_cast<const Load&>(task);
  FileLoader& loader = load.loader;
  if (!loader._stopping.load(std::memory_order_relaxed)) {
    load.file.load(load.requester.offset, load.length);
  }
  // The event loop only takes the whole list.
  task.pNext = loader._loaded.pHead.load(std::memory_order_relaxed);
  while (!loader._loaded.pHead.compare_exchange_weak(task.pNext, &task, std::memory_order_release,
                                                     std::memory_order_relaxed)) {
  }
  loader._wakeupFd.send();
}

void FileLoader::takeLoaded(vector<Requester>& out) {
  LoadedList loads;
  loads.pHead.store(_loaded.pHead.exchange(nullptr, std::memory_order_acquire), std::memory_order_relaxed);
  for (const ThreadPoolTask* pTask = loads.pHead.load(std::memory_order_relaxed); pTask != nullptr;
       pTask = pTask->pNext) {
    out.push_back(static_cast<const Load*>(pTask)->requester);
  }
}

}  // namespace aeronet::internal
