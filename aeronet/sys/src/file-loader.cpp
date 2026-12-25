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
  // The other sends waiting for this region, only used by the event loop.
  vector<Requester> otherRequesters;
};

FileLoader::LoadedList::~LoadedList() {
  for (ThreadPoolTask* pTask = pHead.load(std::memory_order_acquire); pTask != nullptr;) {
    const std::unique_ptr<Load> pLoad(static_cast<Load*>(pTask));
    pTask = pTask->pNext;
  }
}

FileLoader::FileLoader(const EventFd& wakeupFd, uint16_t maxThreads) noexcept
    : _wakeupFd(wakeupFd), _threads(MakeThreadPoolConfig(maxThreads)) {}

bool FileLoader::isLoading(const File& file, std::size_t offset, std::size_t length) const noexcept {
  return std::ranges::any_of(_loads, [&file, offset, length](const Load* pLoad) {
    const std::size_t loadOffset = pLoad->requester.offset;
    return loadOffset < offset + length && offset < loadOffset + pLoad->length && pLoad->file.isSameFile(file);
  });
}

bool FileLoader::load(const File& file, std::size_t length, Requester requester) {
  length = std::min(length, FileLoadProgress::kRegionSize);
  for (Load* pLoad : _loads) {
    const std::size_t loadOffset = pLoad->requester.offset;
    if (loadOffset <= requester.offset && requester.offset + length <= loadOffset + pLoad->length &&
        pLoad->file.isSameFile(file)) {
      pLoad->otherRequesters.push_back(requester);
      return true;
    }
  }
  auto pLoad = std::make_unique<Load>(ThreadPoolTask{&FileLoader::Run}, *this, file, length, requester);
  if (!pLoad->file) [[unlikely]] {
    return false;
  }
  _loads.push_back(pLoad.get());
  // Once queued, owned by the pool, then by the list of the loads done.
  Load* pQueued = pLoad.release();
  if (_threads.submit(*pQueued) != ThreadPool::SubmitStatus::Queued) [[unlikely]] {
    pLoad.reset(pQueued);
    _loads.pop_back();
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
  const ThreadPoolTask* pHead = loads.pHead.load(std::memory_order_relaxed);
  // First, as adding the requesters may throw: the loads done are destroyed on return.
  for (const ThreadPoolTask* pTask = pHead; pTask != nullptr; pTask = pTask->pNext) {
    _loads.erase(std::ranges::find(_loads, static_cast<const Load*>(pTask)));
  }
  for (const ThreadPoolTask* pTask = pHead; pTask != nullptr; pTask = pTask->pNext) {
    const Load& load = static_cast<const Load&>(*pTask);
    out.push_back(load.requester);
    out.insert(out.end(), load.otherRequesters.begin(), load.otherRequesters.end());
  }
}

}  // namespace aeronet::internal
