#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "aeronet/native-handle.hpp"
#include "aeronet/recent-file-loads.hpp"
#include "aeronet/thread-pool-config.hpp"
#include "aeronet/thread-pool-task.hpp"
#include "aeronet/thread-pool.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {

class EventFd;
class File;

namespace internal {

// Loads regions of files in the page cache on background threads, started on demand: an event loop sending a file then
// does not wait for the disk (see File::loadState()). The bytes stay in the page cache, from which the event loop sends
// them as those of any other file. It resumes the sends waiting for them with resumeLoaded() once notified.
class FileLoader {
 public:
  // The file send that a region is loaded for: the one of an HTTP/1 connection (stream 0), or of an HTTP/2 stream.
  struct Requester {
    NativeHandle connectionFd;
    uint32_t streamId;
    // Of the region.
    std::size_t offset;
  };

  // 'wakeupFd' is signaled from a background thread each time a load is done, to wake up the event loop.
  FileLoader(const EventFd& wakeupFd, uint16_t maxThreads) noexcept;

  FileLoader(const FileLoader&) = delete;
  FileLoader(FileLoader&&) = delete;
  FileLoader& operator=(const FileLoader&) = delete;
  FileLoader& operator=(FileLoader&&) = delete;

  // Drops the queued loads, and waits for those in progress.
  ~FileLoader() { _stopping.store(true, std::memory_order_relaxed); }

  // Tells whether a part of a region of 'file' is being loaded: File::loadState() is not reliable meanwhile.
  [[nodiscard]] bool isLoading(const File& file, std::size_t offset, std::size_t length) const noexcept;

  // Tells whether this very region of 'file', which is File::LoadState::Unknown, was loaded recently.
  [[nodiscard]] bool wasLoaded(const File& file, std::size_t offset, std::size_t length) const noexcept;

  // Loads the region of 'file' starting at the offset of 'requester', at most 'length' bytes. 'file' is duplicated: it
  // may be closed meanwhile. A region already being loaded, for another requester, is not loaded twice. Returns false
  // if it cannot be loaded in the background: no descriptor or thread left, or kMaxQueuedLoads loads waiting for a
  // thread. Once loaded, a region 'isUnknown' (see File::LoadState) is the one that wasLoaded() tells.
  [[nodiscard]] bool load(const File& file, std::size_t length, Requester requester, bool isUnknown = false);

  // The threads of the loads, for other work waiting for the disk.
  [[nodiscard]] ThreadPool& threads() noexcept { return _threads; }

  void setMaxThreads(uint16_t maxThreads) noexcept { _threads.setConfig(MakeThreadPoolConfig(maxThreads)); }

  // Tells whether loads done are waiting to be collected.
  [[nodiscard]] bool hasLoaded() const noexcept { return _loaded.pHead.load(std::memory_order_acquire) != nullptr; }

  using Resume = void (*)(void* pContext, const Requester& requester);

  // Calls 'resume' with each requester of the loads done. A failed load is done as well: the send meets the same error.
  // Without allocation: a requester lost for lack of memory would wait forever. 'resume' may start other loads, and
  // must not throw.
  void resumeLoaded(Resume resume, void* pContext);

 private:
  struct Load;

  // The loads done, linked by ThreadPoolTask::pNext.
  struct LoadedList {
    LoadedList() noexcept = default;

    LoadedList(const LoadedList&) = delete;
    LoadedList(LoadedList&&) = delete;
    LoadedList& operator=(const LoadedList&) = delete;
    LoadedList& operator=(LoadedList&&) = delete;

    ~LoadedList();

    std::atomic<ThreadPoolTask*> pHead{nullptr};
  };

  static void Run(ThreadPoolTask& task) noexcept;

  // Each queued load holds a file descriptor, and those of closed connections are not dropped.
  static constexpr uint32_t kMaxQueuedLoads = 256;

  static ThreadPoolConfig MakeThreadPoolConfig(uint16_t maxThreads) noexcept {
    return {.maxQueuedTasks = kMaxQueuedLoads, .maxThreads = maxThreads};
  }

  const EventFd& _wakeupFd;
  // The loads whose requesters were not taken yet, only used by the event loop.
  vector<Load*> _loads;
  RecentFileLoads _recentLoads;
  LoadedList _loaded;
  std::atomic<bool> _stopping{false};
  // Last: its destructor waits for the threads, which use the other members.
  ThreadPool _threads;
};

}  // namespace internal
}  // namespace aeronet
