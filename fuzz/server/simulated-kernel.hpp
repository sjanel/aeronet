#pragma once

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The system calls of a server running in the calling thread on its TCP connections, simulated: the kernel side of its
// sockets (send buffer, MSG_ZEROCOPY sends, their completions and their locked memory), epoll, its maintenance timer
// and the clock. Nothing depends on the time nor on the network, and what the kernel does between two events is told by
// the test. The memory of the zerocopy sends is read again until their completion, as the kernel may: AddressSanitizer
// tells when it was released, and its content when it was modified.
namespace aeronet::fuzz {

// The times of the kernel are in nanoseconds.
inline constexpr int64_t kMillisecond = 1000000;

// The kernel side of a TCP connection of the server, and the application at its other end.
class SimulatedSocket {
 public:
  // ---- What the other end does

  // Sends 'bytes' to the server.
  void send(std::string_view bytes);

  // Ends its output (FIN).
  void shutdownWrite();

  // Resets the connection.
  void reset();

  // Receives and acknowledges up to 'maxBytes' bytes sent by the server, and returns them.
  std::string receive(std::size_t maxBytes);

  // Whether the server ended its output, all received.
  [[nodiscard]] bool endReceived() const noexcept { return _writeEnded && _sendQueue.empty(); }

  // ---- What the kernel of the server does

  // Reports the completion of up to 'maxSends' zerocopy sends, all acknowledged, as copied by the kernel or not. The
  // last ones first if 'lastFirst'.
  void complete(std::size_t maxSends, bool copied = false, bool lastFirst = false);

  // A zerocopy send fails with 'err', once 'nbSendsBefore' others succeeded.
  void failZerocopySend(int err, uint32_t nbSendsBefore) noexcept {
    _nextZerocopyError = err;
    _nbSendsBeforeError = nbSendsBefore;
  }

  void setSendBufferSize(std::size_t size);

  // Called at each write of the server, for the other end to act at the same time.
  std::function<void()> onWrite;

  // ---- State

  // Bytes sent by the server, not acknowledged yet.
  [[nodiscard]] std::size_t queuedBytes() const noexcept { return _queuedBytes; }

  // Whether the kernel may still read the memory of zerocopy sends.
  [[nodiscard]] bool hasZerocopySends() const noexcept { return !_zerocopySends.empty(); }

  // Time since when the other end acknowledges nothing while zerocopy sends are in flight, max() if there is none.
  [[nodiscard]] int64_t stalledSince() const noexcept {
    return _zerocopySends.empty() ? std::numeric_limits<int64_t>::max() : _stalledSince;
  }

  // Whether the server closed it.
  [[nodiscard]] bool closed() const noexcept { return _closed; }

  // Whether the server closed it with a reset, its queued bytes being lost, and for how long the other end acknowledged
  // nothing of its zerocopy sends then (max() without any in flight).
  [[nodiscard]] bool resetByServer() const noexcept { return _resetByServer; }
  [[nodiscard]] int64_t stallDurationAtReset() const noexcept { return _stallDurationAtReset; }

 private:
  friend class SimulatedKernel;
  friend struct SystemCalls;

  // A buffer sent by the server: a copy of its bytes and, for a zerocopy send, the memory that the kernel reads.
  struct Buffer {
    void check() const;

    std::string bytes;
    const char* pMemory{nullptr};
  };

  struct ZerocopySend {
    std::vector<Buffer> buffers;
    std::size_t lockedBytes{0};
    std::size_t nbUnackedBytes{0};
    uint32_t seq{0};
  };

  // Bytes of the send queue: of 'copy', or of a buffer of the zerocopy send numbered 'seq'.
  struct Segment {
    std::string copy;
    std::size_t pos{0};
    std::size_t size{0};
    std::size_t bufferIndex{0};
    uint32_t seq{0};
    bool isZerocopy{false};
  };

  struct Notification {
    uint32_t first;
    uint32_t last;
    bool copied;
  };

  [[nodiscard]] bool isWritable() const noexcept { return 3U * _queuedBytes <= 2U * _sendBufferSize; }
  [[nodiscard]] uint32_t readyEvents() noexcept;
  void wake(uint32_t events) noexcept;
  void releaseSend(std::deque<ZerocopySend>::iterator it);
  void dropSendQueue();
  void onSpaceFreed();
  void checkZerocopyMemory() const;

  ssize_t write(std::span<const std::string_view> buffers, int flags);
  ssize_t read(void* buf, std::size_t len, int flags);
  ssize_t readErrorQueue(msghdr* msg);
  int close();

  std::deque<Segment> _sendQueue;
  std::deque<ZerocopySend> _zerocopySends;
  std::deque<Notification> _errorQueue;
  std::string _received;
  std::size_t _queuedBytes{0};
  std::size_t _sendBufferSize{std::size_t{1} << 20U};
  uint64_t _nbAckedBytes{0};
  int64_t _stalledSince{0};
  int64_t _stallDurationAtReset{std::numeric_limits<int64_t>::max()};
  // The network device may still read the memory of the sends of a reset connection until then.
  int64_t _deviceReadsUntil{0};
  uint32_t _nextSeq{0};
  uint32_t _interest{0};
  int _socketError{0};
  int _nextZerocopyError{0};
  uint32_t _nbSendsBeforeError{0};
  bool _registered{false};
  bool _woken{false};
  bool _noSpace{false};  // the server waits for room (SOCK_NOSPACE)
  bool _inputEnded{false};
  bool _writeEnded{false};
  bool _abortiveClose{false};
  bool _closed{false};
  bool _resetByServer{false};
  bool _dead{false};  // reset by one end
};

class SimulatedKernel {
 public:
  // 'nextStep' is called when the server waits for events and there is none: it does something to the connections or to
  // the clock, and returns false once the test is over (the server must then stop, its wait returning no event).
  explicit SimulatedKernel(std::function<bool()> nextStep);

  SimulatedKernel(const SimulatedKernel&) = delete;
  SimulatedKernel(SimulatedKernel&&) = delete;
  SimulatedKernel& operator=(const SimulatedKernel&) = delete;
  SimulatedKernel& operator=(SimulatedKernel&&) = delete;

  ~SimulatedKernel();

  // The kernel of the server running in the calling thread, null if none.
  [[nodiscard]] static SimulatedKernel* Current() noexcept;

  // Opens a connection to the server, which will accept it. It lives as long as the kernel.
  SimulatedSocket& connect();

  // Called with the connections that the server opens.
  std::function<void(SimulatedSocket&)> onConnected;

  // Called each time the clock moved and the server waits again.
  std::function<void()> onTimeChecked;

  // Lets 'duration' nanoseconds elapse once the server waits, its timer expiring meanwhile.
  void elapse(int64_t duration) noexcept { _elapseUntil = _now + duration; }

  // A handler of the server blocks for 'duration' nanoseconds.
  void block(int64_t duration) noexcept { _now += duration; }

  [[nodiscard]] int64_t now() const noexcept { return _now; }

  // The next waits return as interrupted by a signal, for the server to see an update of its configuration.
  void interruptWait() noexcept { _interruptWait = true; }

  void setMaxLockedBytes(std::size_t maxLockedBytes) noexcept { _maxLockedBytes = maxLockedBytes; }

  // Memory of the zerocopy sends counted against the locked memory limit.
  [[nodiscard]] std::size_t lockedBytes() const noexcept { return _lockedBytes; }

  // ---- The system calls (0 or more, or -1 with errno)

  // The connection of 'fd', null if it is not a simulated one.
  [[nodiscard]] SimulatedSocket* find(int fd) noexcept;

  [[nodiscard]] bool isListener(int fd) const noexcept { return fd == _listenerFd; }
  void onListen(int fd) noexcept { _listenerFd = fd; }
  int accept(sockaddr* pAddress, socklen_t* pAddressLen);
  int connectFrom(int fd);
  int epollControl(int operation, int fd, const epoll_event* pEvent);
  int epollWait(epoll_event* pEvents, int maxEvents, int timeoutMs);
  void setTimer(int fd, int64_t value, int64_t interval) noexcept;
  void sleep(int64_t duration);
  int getOption(SimulatedSocket& socket, int level, int name, void* pValue, socklen_t* pLen);
  int setOption(SimulatedSocket& socket, int level, int name, const void* pValue);
  int close(int fd);

 private:
  friend class SimulatedSocket;

  // Moves the clock to 'time', the memory of the reset connections being read until then.
  void moveClock(int64_t time);
  int collectEvents(epoll_event* pEvents, int maxEvents);

  std::function<bool()> _nextStep;
  std::map<int, std::unique_ptr<SimulatedSocket>> _sockets;
  std::vector<std::unique_ptr<SimulatedSocket>> _closedSockets;
  std::deque<int> _pendingAccepts;
  int64_t _now{int64_t{1} << 40U};
  int64_t _elapseUntil{0};
  int64_t _timerExpiry{std::numeric_limits<int64_t>::max()};
  int64_t _timerInterval{0};
  std::size_t _lockedBytes{0};
  std::size_t _maxLockedBytes{std::numeric_limits<std::size_t>::max()};
  int _listenerFd{-1};
  int _timerFd{-1};
  int _nbWaitsWithoutStep{0};
  bool _timerExpired{false};
  bool _interruptWait{false};
};

}  // namespace aeronet::fuzz
