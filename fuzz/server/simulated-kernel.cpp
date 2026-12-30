#include "simulated-kernel.hpp"

#include <gtest/gtest.h>
#include <linux/errqueue.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>  // not netinet/tcp.h, whose tcp_info has no tcpi_bytes_acked
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include <iterator>
#include <utility>

namespace aeronet::fuzz {

namespace {

// As long as the server keeps the memory of the sends of a reset connection.
constexpr int64_t kDeviceReadsAfterReset = 1000 * kMillisecond;
constexpr std::size_t kPageSize = 4096;

thread_local SimulatedKernel* pCurrentKernel = nullptr;

int Fail(int err) noexcept {
  errno = err;
  return -1;
}

}  // namespace

// ============================
// SimulatedSocket
// ============================

void SimulatedSocket::Buffer::check() const {
  if (pMemory != nullptr && std::memcmp(pMemory, bytes.data(), bytes.size()) != 0) {
    ADD_FAILURE() << "the memory of a zerocopy send was modified while the kernel may read it";
  }
}

void SimulatedSocket::wake(uint32_t events) noexcept {
  _woken = _woken || (_registered && (events & (_interest | EPOLLERR | EPOLLHUP)) != 0);
}

uint32_t SimulatedSocket::readyEvents() noexcept {
  uint32_t events = 0;
  if (!_received.empty() || _inputEnded || _dead) {
    events |= EPOLLIN;
  }
  if (_inputEnded || _dead) {
    events |= EPOLLRDHUP;
  }
  if (_dead || (_inputEnded && _writeEnded)) {
    events |= EPOLLHUP;
  }
  if (_dead || isWritable()) {
    events |= EPOLLOUT;
  } else if ((_interest & EPOLLOUT) != 0) {
    _noSpace = true;
  }
  if (!_errorQueue.empty() || _socketError != 0) {
    events |= EPOLLERR;
  }
  return events & (_interest | EPOLLERR | EPOLLHUP);
}

void SimulatedSocket::send(std::string_view bytes) {
  if (_closed || _dead || bytes.empty()) {
    return;
  }
  _received.append(bytes);
  wake(EPOLLIN);
}

void SimulatedSocket::shutdownWrite() {
  if (!_closed && !_dead && !_inputEnded) {
    _inputEnded = true;
    wake(EPOLLIN | EPOLLRDHUP);
  }
}

void SimulatedSocket::reset() {
  if (_closed || _dead) {
    return;
  }
  _dead = true;
  _socketError = ECONNRESET;
  _received.clear();
  dropSendQueue();
  // The kernel reads their memory no longer: their completions are reported.
  while (!_zerocopySends.empty()) {
    releaseSend(_zerocopySends.begin());
  }
  wake(EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP);
}

void SimulatedSocket::dropSendQueue() {
  _sendQueue.clear();
  _queuedBytes = 0;
  for (ZerocopySend& zerocopySend : _zerocopySends) {
    zerocopySend.nbUnackedBytes = 0;
  }
}

std::string SimulatedSocket::receive(std::size_t maxBytes) {
  std::string out;
  while (out.size() < maxBytes && !_sendQueue.empty()) {
    Segment& segment = _sendQueue.front();
    const std::size_t nbBytes = std::min(maxBytes - out.size(), segment.size - segment.pos);
    if (segment.isZerocopy) {
      const auto it = std::ranges::find(_zerocopySends, segment.seq, &ZerocopySend::seq);
      // What the kernel sends now, which must be what the server gave.
      const Buffer& buffer = it->buffers[segment.bufferIndex];
      out.append(buffer.pMemory + segment.pos, nbBytes);
      if (std::memcmp(buffer.pMemory + segment.pos, buffer.bytes.data() + segment.pos, nbBytes) != 0) {
        ADD_FAILURE() << "the memory of a zerocopy send was modified before the kernel sent it";
      }
      it->nbUnackedBytes -= nbBytes;
    } else {
      out.append(segment.copy, segment.pos, nbBytes);
    }
    segment.pos += nbBytes;
    if (segment.pos == segment.size) {
      _sendQueue.pop_front();
    }
  }
  if (!out.empty()) {
    _queuedBytes -= out.size();
    _nbAckedBytes += out.size();
    _stalledSince = SimulatedKernel::Current()->now();
    onSpaceFreed();
  }
  return out;
}

void SimulatedSocket::onSpaceFreed() {
  if (_noSpace && isWritable()) {
    _noSpace = false;
    wake(EPOLLOUT);
  }
}

void SimulatedSocket::setSendBufferSize(std::size_t size) {
  _sendBufferSize = size;
  onSpaceFreed();
}

void SimulatedSocket::releaseSend(std::deque<ZerocopySend>::iterator it) {
  for (const Buffer& buffer : it->buffers) {
    buffer.check();
  }
  SimulatedKernel::Current()->_lockedBytes -= it->lockedBytes;
  // The kernel extends the last notification when it can.
  if (!_errorQueue.empty() && _errorQueue.back().last + 1U == it->seq && !_errorQueue.back().copied) {
    _errorQueue.back().last = it->seq;
  } else {
    _errorQueue.push_back({it->seq, it->seq, false});
  }
  _zerocopySends.erase(it);
}

void SimulatedSocket::complete(std::size_t maxSends, bool copied, bool lastFirst) {
  bool completed = false;
  for (; maxSends != 0; --maxSends) {
    const auto isAcked = [](const ZerocopySend& zerocopySend) { return zerocopySend.nbUnackedBytes == 0; };
    auto it = std::ranges::find_if(_zerocopySends, isAcked);
    if (it == _zerocopySends.end()) {
      break;
    }
    if (lastFirst) {
      while (std::next(it) != _zerocopySends.end() && isAcked(*std::next(it))) {
        ++it;
      }
    }
    releaseSend(it);
    _errorQueue.back().copied = copied;
    completed = true;
  }
  if (completed && !_closed) {
    wake(EPOLLERR);
  }
}

void SimulatedSocket::checkZerocopyMemory() const {
  for (const ZerocopySend& zerocopySend : _zerocopySends) {
    for (const Buffer& buffer : zerocopySend.buffers) {
      buffer.check();
    }
  }
}

ssize_t SimulatedSocket::write(std::span<const std::string_view> buffers, int flags) {
  if (onWrite) {
    onWrite();
  }
  if (_dead || _writeEnded) {
    _socketError = 0;
    return Fail(EPIPE);
  }
  std::size_t size = 0;
  for (const std::string_view buffer : buffers) {
    size += buffer.size();
  }
  const std::size_t room = _sendBufferSize - std::min(_sendBufferSize, _queuedBytes);
  const bool isZerocopy = (flags & MSG_ZEROCOPY) != 0;
  SimulatedKernel& kernel = *SimulatedKernel::Current();
  ZerocopySend zerocopySend;
  if (isZerocopy) {
    // Much more than the room would count against the locked memory for nothing.
    EXPECT_LE(size, std::min(room, std::size_t{2} << 20U) + (std::size_t{128} << 10U)) << "zerocopy send too large";
    if (_nextZerocopyError != 0 && _nbSendsBeforeError-- == 0) {
      return Fail(std::exchange(_nextZerocopyError, 0));
    }
    // The whole message counts until the completion of what the socket takes.
    zerocopySend.lockedBytes = ((size / kPageSize) + 2U) * kPageSize;
    if (kernel._lockedBytes + zerocopySend.lockedBytes > kernel._maxLockedBytes) {
      return Fail(ENOBUFS);
    }
    zerocopySend.seq = _nextSeq;
  }
  const std::size_t nbWritten = std::min(size, room);
  _noSpace = _noSpace || nbWritten < size;
  if (nbWritten == 0) {
    return Fail(EAGAIN);
  }
  if (isZerocopy) {
    if (_zerocopySends.empty()) {
      _stalledSince = kernel.now();
    }
    ++_nextSeq;
    kernel._lockedBytes += zerocopySend.lockedBytes;
    zerocopySend.nbUnackedBytes = nbWritten;
  }
  std::size_t remaining = nbWritten;
  for (const std::string_view buffer : buffers) {
    const std::string_view taken = buffer.substr(0, remaining);
    remaining -= taken.size();
    if (taken.empty()) {
      continue;
    }
    if (isZerocopy) {
      _sendQueue.push_back({.copy = {},
                            .size = taken.size(),
                            .bufferIndex = zerocopySend.buffers.size(),
                            .seq = zerocopySend.seq,
                            .isZerocopy = true});
      zerocopySend.buffers.push_back({std::string(taken), taken.data()});
    } else {
      _sendQueue.push_back({.copy = std::string(taken), .size = taken.size()});
    }
  }
  if (isZerocopy) {
    _zerocopySends.push_back(std::move(zerocopySend));
  }
  _queuedBytes += nbWritten;
  return static_cast<ssize_t>(nbWritten);
}

ssize_t SimulatedSocket::read(void* buf, std::size_t len, int flags) {
  if (_socketError != 0) {
    return Fail(std::exchange(_socketError, 0));
  }
  if (_received.empty()) {
    return _inputEnded || _dead ? 0 : Fail(EAGAIN);
  }
  const std::size_t nbBytes = std::min(len, _received.size());
  std::memcpy(buf, _received.data(), nbBytes);
  if ((flags & MSG_PEEK) == 0) {
    _received.erase(0, nbBytes);
  }
  return static_cast<ssize_t>(nbBytes);
}

ssize_t SimulatedSocket::readErrorQueue(msghdr* msg) {
  if (_errorQueue.empty()) {
    return Fail(EAGAIN);
  }
  const Notification notification = _errorQueue.front();
  _errorQueue.pop_front();
  auto* pControl = static_cast<cmsghdr*>(msg->msg_control);
  pControl->cmsg_len = CMSG_LEN(sizeof(sock_extended_err));
  pControl->cmsg_level = SOL_IP;
  pControl->cmsg_type = IP_RECVERR;
  sock_extended_err err{};
  err.ee_origin = SO_EE_ORIGIN_ZEROCOPY;
  err.ee_code = notification.copied ? SO_EE_CODE_ZEROCOPY_COPIED : 0;
  err.ee_info = notification.first;
  err.ee_data = notification.last;
  std::memcpy(CMSG_DATA(pControl), &err, sizeof(err));
  msg->msg_controllen = pControl->cmsg_len;
  msg->msg_flags = MSG_ERRQUEUE;
  return 0;
}

int SimulatedSocket::close() {
  _closed = true;
  _registered = false;
  if (_dead) {
    return 0;
  }
  // The kernel also resets the connection when some input was not read.
  _resetByServer = _abortiveClose || !_received.empty();
  if (!_abortiveClose && !_zerocopySends.empty()) {
    ADD_FAILURE() << "closed without a reset while the kernel may read the memory of zerocopy sends";
  }
  if (_resetByServer) {
    const int64_t now = SimulatedKernel::Current()->now();
    if (!_zerocopySends.empty()) {
      _stallDurationAtReset = now - _stalledSince;
    }
    dropSendQueue();
    _dead = true;
    _deviceReadsUntil = now + kDeviceReadsAfterReset;
  }
  _writeEnded = true;
  return 0;
}

// ============================
// SimulatedKernel
// ============================

SimulatedKernel::SimulatedKernel(std::function<bool()> nextStep) : _nextStep(std::move(nextStep)) {
  pCurrentKernel = this;
}

SimulatedKernel::~SimulatedKernel() {
  pCurrentKernel = nullptr;
  for (const auto& [fd, pSocket] : _sockets) {
    ::syscall(SYS_close, fd);  // never accepted
  }
}

SimulatedKernel* SimulatedKernel::Current() noexcept { return pCurrentKernel; }

SimulatedSocket* SimulatedKernel::find(int fd) noexcept {
  const auto it = _sockets.find(fd);
  return it == _sockets.end() ? nullptr : it->second.get();
}

SimulatedSocket& SimulatedKernel::connect() {
  // Its descriptor is the one of a real socket, for its number to be unique in the process.
  const int fd = static_cast<int>(::syscall(SYS_socket, AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  EXPECT_GE(fd, 0) << std::strerror(errno);
  _pendingAccepts.push_back(fd);
  return *_sockets.emplace(fd, std::make_unique<SimulatedSocket>()).first->second;
}

int SimulatedKernel::accept(sockaddr* pAddress, socklen_t* pAddressLen) {
  if (_pendingAccepts.empty()) {
    return Fail(EAGAIN);
  }
  const int fd = _pendingAccepts.front();
  _pendingAccepts.pop_front();
  // Not a loopback address: MSG_ZEROCOPY is not used for them by default.
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(40000);
  address.sin_addr.s_addr = htonl(0x0A090002);
  std::memcpy(pAddress, &address, std::min<std::size_t>(sizeof(address), *pAddressLen));
  *pAddressLen = sizeof(address);
  return fd;
}

int SimulatedKernel::connectFrom(int fd) {
  SimulatedSocket& socket = *_sockets.emplace(fd, std::make_unique<SimulatedSocket>()).first->second;
  if (onConnected) {
    onConnected(socket);
  }
  return 0;
}

int SimulatedKernel::epollControl(int operation, int fd, const epoll_event* pEvent) {
  SimulatedSocket& socket = *find(fd);
  if (operation == EPOLL_CTL_DEL) {
    socket._registered = false;
    socket._woken = false;
    return 0;
  }
  if ((operation == EPOLL_CTL_ADD) == socket._registered) {
    ADD_FAILURE() << "epoll_ctl(" << (operation == EPOLL_CTL_ADD ? "ADD" : "MOD") << ") of a socket already "
                  << (socket._registered ? "registered" : "removed");
  }
  socket._registered = true;
  socket._interest = pEvent->events;
  // Reported again if it is ready, even if it was before.
  socket._woken = socket.readyEvents() != 0;
  return 0;
}

int SimulatedKernel::collectEvents(epoll_event* pEvents, int maxEvents) {
  int nbEvents = 0;
  const auto add = [&](int fd, uint32_t events) {
    pEvents[nbEvents].events = events;
    pEvents[nbEvents].data.fd = fd;
    ++nbEvents;
  };
  if (!_pendingAccepts.empty() && nbEvents != maxEvents) {
    add(_listenerFd, EPOLLIN);
  }
  if (_timerExpired && nbEvents != maxEvents) {
    _timerExpired = false;
    add(_timerFd, EPOLLIN);
  }
  for (const auto& [fd, pSocket] : _sockets) {
    if (nbEvents == maxEvents) {
      break;
    }
    if (pSocket->_woken) {
      pSocket->_woken = false;
      if (const uint32_t events = pSocket->readyEvents(); events != 0) {
        add(fd, events);
      }
    }
  }
  return nbEvents;
}

void SimulatedKernel::moveClock(int64_t time) {
  _now = time;
  for (const auto& pSocket : _closedSockets) {
    if (_now >= pSocket->_deviceReadsUntil) {
      for (const SimulatedSocket::ZerocopySend& zerocopySend : pSocket->_zerocopySends) {
        _lockedBytes -= zerocopySend.lockedBytes;
      }
      pSocket->_zerocopySends.clear();
    }
  }
}

int SimulatedKernel::epollWait(epoll_event* pEvents, int maxEvents, int timeoutMs) {
  // The device reads the memory of the sends of a reset connection at any time.
  for (const auto& pSocket : _closedSockets) {
    pSocket->checkZerocopyMemory();
  }
  static constexpr int kMaxWaitsWithoutStep = 100000;
  if (++_nbWaitsWithoutStep == kMaxWaitsWithoutStep) {
    ADD_FAILURE() << "the server does not wait for the next events";
    std::abort();
  }
  const int64_t timeout = _now + (timeoutMs * kMillisecond);
  for (;;) {
    if (_now >= _timerExpiry) {
      _timerExpired = true;
      _timerExpiry = _now + _timerInterval;
    }
    if (const int nbEvents = collectEvents(pEvents, maxEvents); nbEvents != 0) {
      return nbEvents;
    }
    if (timeoutMs == 0) {
      return 0;
    }
    if (std::exchange(_interruptWait, false)) {
      return Fail(EINTR);
    }
    if (_now < _elapseUntil) {
      moveClock(std::max(_now, std::min({_elapseUntil, _timerExpiry, timeout})));
      if (onTimeChecked) {
        onTimeChecked();
      }
      if (_now >= timeout && _now < _timerExpiry) {
        return 0;
      }
      continue;
    }
    _nbWaitsWithoutStep = 0;
    if (!_nextStep()) {
      return 0;
    }
  }
}

void SimulatedKernel::setTimer(int fd, int64_t value, int64_t interval) noexcept {
  _timerFd = fd;
  _timerExpiry = value == 0 ? std::numeric_limits<int64_t>::max() : _now + value;
  _timerInterval = interval;
  _timerExpired = false;
}

void SimulatedKernel::sleep(int64_t duration) {
  for (const auto& pSocket : _closedSockets) {
    pSocket->checkZerocopyMemory();
  }
  moveClock(_now + duration);
}

int SimulatedKernel::getOption(SimulatedSocket& socket, int level, int name, void* pValue, socklen_t* pLen) {
  if (level == SOL_SOCKET && name == SO_ERROR) {
    const int err = std::exchange(socket._socketError, 0);
    std::memcpy(pValue, &err, sizeof(err));
    return 0;
  }
  if (level == SOL_SOCKET && name == SO_MEMINFO) {
    uint32_t memInfo[SK_MEMINFO_VARS]{};
    memInfo[SK_MEMINFO_SNDBUF] = static_cast<uint32_t>(socket._sendBufferSize);
    memInfo[SK_MEMINFO_WMEM_QUEUED] = static_cast<uint32_t>(socket._queuedBytes);
    std::memcpy(pValue, memInfo, std::min<std::size_t>(*pLen, sizeof(memInfo)));
    return 0;
  }
  if (level == IPPROTO_TCP && name == TCP_INFO) {
    tcp_info info{};
    info.tcpi_bytes_acked = socket._nbAckedBytes;
    std::memcpy(pValue, &info, std::min<std::size_t>(*pLen, sizeof(info)));
    return 0;
  }
  ADD_FAILURE() << "getsockopt(" << level << ", " << name << ") is not simulated";
  return Fail(ENOPROTOOPT);
}

int SimulatedKernel::setOption(SimulatedSocket& socket, int level, int name, const void* pValue) {
  if (level == SOL_SOCKET && name == SO_LINGER) {
    const auto* pLinger = static_cast<const linger*>(pValue);
    socket._abortiveClose = pLinger->l_onoff != 0 && pLinger->l_linger == 0;
  }
  // The others have no effect here.
  return 0;
}

int SimulatedKernel::close(int fd) {
  const auto it = _sockets.find(fd);
  it->second->close();
  _closedSockets.push_back(std::move(it->second));
  _sockets.erase(it);
  std::erase(_pendingAccepts, fd);
  return static_cast<int>(::syscall(SYS_close, fd));
}

namespace {

// The simulated connection of 'fd', null if the thread runs no simulated server or for another descriptor.
SimulatedSocket* Find(int fd) noexcept { return pCurrentKernel == nullptr ? nullptr : pCurrentKernel->find(fd); }

int64_t ToNanoseconds(const timespec& ts) noexcept { return (int64_t{ts.tv_sec} * 1000000000) + ts.tv_nsec; }

}  // namespace

// Access of the system calls below to the connections.
struct SystemCalls {
  static ssize_t Write(SimulatedSocket& socket, std::span<const std::string_view> buffers, int flags) {
    return socket.write(buffers, flags);
  }
  static ssize_t Read(SimulatedSocket& socket, void* buf, std::size_t len, int flags) {
    return socket.read(buf, len, flags);
  }
  static ssize_t ReadErrorQueue(SimulatedSocket& socket, msghdr* msg) { return socket.readErrorQueue(msg); }
  static int NbReceivedBytes(const SimulatedSocket& socket) { return static_cast<int>(socket._received.size()); }
  static int Shutdown(SimulatedSocket& socket, int how) {
    socket._writeEnded = socket._writeEnded || how != SHUT_RD;
    socket._inputEnded = socket._inputEnded || how != SHUT_WR;
    return socket._dead ? Fail(ENOTCONN) : 0;
  }
};

}  // namespace aeronet::fuzz

// ============================
// System calls
// ============================

// Those of the C library (and their interceptors of the sanitizers) are replaced in the whole executable: the calls on
// the other descriptors, or out of a simulated server, go to the kernel.

using aeronet::fuzz::pCurrentKernel;
using aeronet::fuzz::SimulatedSocket;
using aeronet::fuzz::SystemCalls;

// NOLINTBEGIN(readability-inconsistent-declaration-parameter-name)
extern "C" {

int listen(int fd, int backlog) noexcept {
  if (pCurrentKernel != nullptr) {
    pCurrentKernel->onListen(fd);
  }
  return static_cast<int>(::syscall(SYS_listen, fd, backlog));
}

int accept4(int fd, sockaddr* pAddress, socklen_t* pAddressLen, int flags) {
  if (pCurrentKernel != nullptr && pCurrentKernel->isListener(fd)) {
    return pCurrentKernel->accept(pAddress, pAddressLen);
  }
  return static_cast<int>(::syscall(SYS_accept4, fd, pAddress, pAddressLen, flags));
}

int connect(int fd, const sockaddr* pAddress, socklen_t addressLen) {
  if (pCurrentKernel != nullptr) {
    return pCurrentKernel->connectFrom(fd);
  }
  return static_cast<int>(::syscall(SYS_connect, fd, pAddress, addressLen));
}

int epoll_ctl(int epollFd, int operation, int fd, epoll_event* pEvent) noexcept {
  if (aeronet::fuzz::Find(fd) != nullptr) {
    return pCurrentKernel->epollControl(operation, fd, pEvent);
  }
  return static_cast<int>(::syscall(SYS_epoll_ctl, epollFd, operation, fd, pEvent));
}

int epoll_wait(int epollFd, epoll_event* pEvents, int maxEvents, int timeoutMs) {
  if (pCurrentKernel != nullptr) {
    return pCurrentKernel->epollWait(pEvents, maxEvents, timeoutMs);
  }
  return static_cast<int>(::syscall(SYS_epoll_pwait, epollFd, pEvents, maxEvents, timeoutMs, nullptr, 0));
}

int timerfd_settime(int fd, int flags, const itimerspec* pNewValue, itimerspec* pOldValue) noexcept {
  if (pCurrentKernel != nullptr) {
    pCurrentKernel->setTimer(fd, aeronet::fuzz::ToNanoseconds(pNewValue->it_value),
                             aeronet::fuzz::ToNanoseconds(pNewValue->it_interval));
    return 0;
  }
  return static_cast<int>(::syscall(SYS_timerfd_settime, fd, flags, pNewValue, pOldValue));
}

int clock_gettime(clockid_t clockId, timespec* pTime) noexcept {
  if (pCurrentKernel != nullptr && (clockId == CLOCK_MONOTONIC || clockId == CLOCK_MONOTONIC_COARSE)) {
    pTime->tv_sec = pCurrentKernel->now() / 1000000000;
    pTime->tv_nsec = pCurrentKernel->now() % 1000000000;
    return 0;
  }
  return static_cast<int>(::syscall(SYS_clock_gettime, clockId, pTime));
}

int nanosleep(const timespec* pDuration, timespec* pRemaining) {
  if (pCurrentKernel != nullptr) {
    pCurrentKernel->sleep(aeronet::fuzz::ToNanoseconds(*pDuration));
    return 0;
  }
  return static_cast<int>(::syscall(SYS_nanosleep, pDuration, pRemaining));
}

ssize_t send(int fd, const void* buf, size_t len, int flags) {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    const std::string_view buffers[]{{static_cast<const char*>(buf), len}};
    return SystemCalls::Write(*pSocket, buffers, flags);
  }
  return ::syscall(SYS_sendto, fd, buf, len, flags, nullptr, 0);
}

ssize_t sendmsg(int fd, const msghdr* msg, int flags) {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    std::vector<std::string_view> buffers;
    for (const iovec& buffer : std::span<const iovec>(msg->msg_iov, msg->msg_iovlen)) {
      buffers.emplace_back(static_cast<const char*>(buffer.iov_base), buffer.iov_len);
    }
    return SystemCalls::Write(*pSocket, buffers, flags);
  }
  return ::syscall(SYS_sendmsg, fd, msg, flags);
}

ssize_t sendfile(int outFd, int inFd, off_t* pOffset, size_t count) noexcept {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(outFd)) {
    std::string bytes(count, '\0');
    const ssize_t nbRead = ::pread(inFd, bytes.data(), bytes.size(), *pOffset);
    if (nbRead <= 0) {
      return nbRead;
    }
    const std::string_view buffers[]{std::string_view(bytes).substr(0, static_cast<std::size_t>(nbRead))};
    const ssize_t nbWritten = SystemCalls::Write(*pSocket, buffers, 0);
    if (nbWritten > 0) {
      *pOffset += nbWritten;
    }
    return nbWritten;
  }
  return ::syscall(SYS_sendfile, outFd, inFd, pOffset, count);
}

ssize_t recv(int fd, void* buf, size_t len, int flags) {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    return SystemCalls::Read(*pSocket, buf, len, flags);
  }
  return ::syscall(SYS_recvfrom, fd, buf, len, flags, nullptr, nullptr);
}

ssize_t recvmsg(int fd, msghdr* msg, int flags) {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd); pSocket != nullptr && (flags & MSG_ERRQUEUE) != 0) {
    return SystemCalls::ReadErrorQueue(*pSocket, msg);
  }
  return ::syscall(SYS_recvmsg, fd, msg, flags);
}

int getsockopt(int fd, int level, int name, void* pValue, socklen_t* pLen) noexcept {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    return pCurrentKernel->getOption(*pSocket, level, name, pValue, pLen);
  }
  return static_cast<int>(::syscall(SYS_getsockopt, fd, level, name, pValue, pLen));
}

int setsockopt(int fd, int level, int name, const void* pValue, socklen_t len) noexcept {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    return pCurrentKernel->setOption(*pSocket, level, name, pValue);
  }
  return static_cast<int>(::syscall(SYS_setsockopt, fd, level, name, pValue, len));
}

int ioctl(int fd, unsigned long request, ...) noexcept {
  va_list args;
  va_start(args, request);
  void* pArg = va_arg(args, void*);
  va_end(args);
  if (const SimulatedSocket* pSocket = aeronet::fuzz::Find(fd); pSocket != nullptr && request == FIONREAD) {
    *static_cast<int*>(pArg) = SystemCalls::NbReceivedBytes(*pSocket);
    return 0;
  }
  return static_cast<int>(::syscall(SYS_ioctl, fd, request, pArg));
}

int shutdown(int fd, int how) noexcept {
  if (SimulatedSocket* pSocket = aeronet::fuzz::Find(fd)) {
    return SystemCalls::Shutdown(*pSocket, how);
  }
  return static_cast<int>(::syscall(SYS_shutdown, fd, how));
}

int close(int fd) {
  if (aeronet::fuzz::Find(fd) != nullptr) {
    return pCurrentKernel->close(fd);
  }
  return static_cast<int>(::syscall(SYS_close, fd));
}

}  // extern "C"
// NOLINTEND(readability-inconsistent-declaration-parameter-name)
