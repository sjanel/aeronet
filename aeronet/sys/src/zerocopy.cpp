#include "aeronet/zerocopy.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <span>
#include <string_view>

// Ensure timespec is defined before including linux/errqueue.h
#include <linux/errqueue.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>  // not netinet/tcp.h, whose tcp_info has no tcpi_bytes_acked
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>  // NOLINT(misc-include-cleaner) used by iovec

#include "aeronet/native-handle.hpp"
#include "aeronet/system-error.hpp"

namespace aeronet {

namespace {

[[nodiscard]] bool IsRecvErr(const cmsghdr& cmsg) noexcept {
  return (cmsg.cmsg_level == SOL_IP && cmsg.cmsg_type == IP_RECVERR) ||
         (cmsg.cmsg_level == SOL_IPV6 && cmsg.cmsg_type == IPV6_RECVERR);
}

// The size of the next send. The kernel counts the whole message against the locked memory limit, until the completion
// of what the socket took of it: a message much larger than its room would exhaust this limit for nothing.
std::size_t NextSendSize(NativeHandle fd, std::size_t size) noexcept {
  // Sent beyond the room of the socket: it is full once it does not take all of it.
  static constexpr std::size_t kMargin = 128UL * 1024;
  // A send counts whole until its last byte is acknowledged. Half of the largest send buffer by default (tcp_wmem).
  static constexpr std::uint32_t kMaxRoom = 2U << 20U;

  if (size <= kMargin) {
    return size;
  }
  std::uint32_t room = kMaxRoom;
  std::uint32_t memInfo[SK_MEMINFO_VARS]{};
  socklen_t len = sizeof(memInfo);
  // NOLINTNEXTLINE(misc-include-cleaner)
  if (::getsockopt(fd, SOL_SOCKET, SO_MEMINFO, memInfo, &len) == 0) {
    const std::uint32_t capacity = memInfo[SK_MEMINFO_SNDBUF];
    room = std::min(room, capacity - std::min(capacity, memInfo[SK_MEMINFO_WMEM_QUEUED]));
  }
  return std::min(size, room + kMargin);
}

ZerocopySendStatus StatusOfError(int err) noexcept {
  if (err == error::kWouldBlock) {
    return ZerocopySendStatus::WouldBlock;
  }
  if (err == error::kInterrupted) {
    return ZerocopySendStatus::Interrupted;
  }
  if (err == error::kNoBufferSpace) {
    return ZerocopySendStatus::NoBufferSpace;
  }
  return error::IsNotSupported(err) ? ZerocopySendStatus::NotSupported : ZerocopySendStatus::Error;
}

}  // namespace

ZeroCopyEnableResult EnableZeroCopy(NativeHandle fd) noexcept {
  int optVal = 1;
  // NOLINTNEXTLINE(misc-include-cleaner)
  if (::setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &optVal, sizeof(optVal)) == -1) {
    // ENOPROTOOPT means the kernel or socket type doesn't support zerocopy
    if (errno == ENOPROTOOPT || error::IsNotSupported(errno)) {
      return ZeroCopyEnableResult::NotSupported;
    }
    return ZeroCopyEnableResult::Error;
  }

  return ZeroCopyEnableResult::Enabled;
}

int64_t AckedBytes(NativeHandle fd) noexcept {
  tcp_info info{};
  socklen_t len = sizeof(info);
  return ::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) == 0 ? static_cast<int64_t>(info.tcpi_bytes_acked) : -1;
}

ZerocopySendResult ZeroCopyState::send(NativeHandle fd, std::span<const std::string_view> buffers) {
  assert(buffers.size() <= kMaxBuffers);

  iovec iov[kMaxBuffers];  // NOLINT(misc-include-cleaner) it's in sys/uio.h (included)
  iovec* pEnd = iov;
  std::size_t remaining = 0;
  for (const std::string_view buffer : buffers) {
    if (!buffer.empty()) {
      *pEnd++ = {const_cast<char*>(buffer.data()), buffer.size()};
      remaining += buffer.size();
    }
  }
  assert(remaining != 0);

  msghdr msg{};
  msg.msg_iov = iov;

  ZerocopySendResult result;
  for (;;) {
    // The next buffers, the last one being cut if needed.
    const std::size_t sendSize = NextSendSize(fd, remaining);
    iovec* pLast = msg.msg_iov;
    std::size_t size = pLast->iov_len;
    while (size < sendSize) {
      size += (++pLast)->iov_len;
    }
    const std::size_t cutSize = size - sendSize;
    pLast->iov_len -= cutSize;
    msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(pLast + 1 - msg.msg_iov);

    const auto nbWritten = ::sendmsg(fd, &msg, MSG_ZEROCOPY | MSG_NOSIGNAL);
    if (nbWritten < 0) {
      result.status = StatusOfError(LastSystemError());
      if (result.status == ZerocopySendStatus::Error && result.bytesSent != 0) {
        result.status = ZerocopySendStatus::Interrupted;
      }
      return result;
    }
    // A send of a non-empty message never returns 0.
    assert(nbWritten != 0);

    // The kernel numbered this send. A send that fails gives its sequence number back.
    ++seqHi;
    const auto bytesSent = static_cast<std::size_t>(nbWritten);
    result.bytesSent += bytesSent;
    if (bytesSent != sendSize) {
      result.status = ZerocopySendStatus::WouldBlock;
      return result;
    }
    remaining -= sendSize;
    if (remaining == 0) {
      return result;
    }
    msg.msg_iov = pLast;
    if (cutSize == 0) {
      ++msg.msg_iov;
    } else {
      *pLast = {static_cast<char*>(pLast->iov_base) + pLast->iov_len, cutSize};
    }
  }
}

ZerocopyCompletions ZeroCopyState::pollCompletions(NativeHandle fd) noexcept {
  ZerocopyCompletions completions;

  // The kernel appends the address of the offender to the notification (a sockaddr_in6 at most): without room for it,
  // the control message would be truncated (MSG_CTRUNC).
  alignas(cmsghdr) char controlBuf[CMSG_SPACE(sizeof(sock_extended_err) + sizeof(sockaddr_in6))];

  while (pendingCompletions()) {
    msghdr msg{};
    msg.msg_control = controlBuf;
    msg.msg_controllen = sizeof(controlBuf);

    // MSG_ERRQUEUE reads never block: EAGAIN tells that no more notification is available. Stop on any error as well.
    if (::recvmsg(fd, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) == -1) {
      break;
    }

    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (!IsRecvErr(*cmsg)) {
        continue;
      }
      const auto* serr = reinterpret_cast<const sock_extended_err*>(CMSG_DATA(cmsg));
      if (serr->ee_origin != SO_EE_ORIGIN_ZEROCOPY || serr->ee_errno != 0) {
        continue;
      }
      // ee_info and ee_data are the sequence numbers of the first and last completed sends.
      const std::uint32_t nbSends = serr->ee_data - serr->ee_info + 1U;
      complete(serr->ee_info, serr->ee_data);
      completions.nbSends += nbSends;
      if ((serr->ee_code & SO_EE_CODE_ZEROCOPY_COPIED) != 0) {
        completions.nbCopiedSends += nbSends;
      }
    }
  }

  return completions;
}

}  // namespace aeronet
