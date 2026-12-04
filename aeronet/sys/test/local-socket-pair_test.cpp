// The loopback TCP socket pair of EventFd and TimerFd on Windows: connected, non-blocking, closed abortively.

#include <gtest/gtest.h>
#include <winsock2.h>

#include <initializer_list>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"

namespace aeronet {

namespace {

class LocalSocketPairTest : public ::testing::Test {
 protected:
  void SetUp() override {
    NativeHandle readEnd = kInvalidHandle;
    NativeHandle writeEnd = kInvalidHandle;
    CreateLocalSocketPair(readEnd, writeEnd);
    _readFd = BaseFd(readEnd);
    _writeFd = BaseFd(writeEnd);
    ASSERT_TRUE(_readFd && _writeFd);
  }

  BaseFd _readFd;
  BaseFd _writeFd;
};

TEST_F(LocalSocketPairTest, BytesSentOnTheWriteEndArriveOnTheReadEnd) {
  static constexpr char kByte = 'x';
  ASSERT_EQ(::send(_writeFd.fd(), &kByte, 1, 0), 1);
  // The read end is non-blocking: wait for the byte up to 5 s.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  char received = 0;
  int ret = ::recv(_readFd.fd(), &received, 1, 0);
  while (ret == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK && std::chrono::steady_clock::now() < deadline) {
    ::Sleep(1);
    ret = ::recv(_readFd.fd(), &received, 1, 0);
  }
  ASSERT_EQ(ret, 1);
  EXPECT_EQ(received, kByte);
}

TEST_F(LocalSocketPairTest, BothEndsAreNonBlocking) {
  for (const NativeHandle fd : {_readFd.fd(), _writeFd.fd()}) {
    char byte = 0;
    const int ret = ::recv(fd, &byte, 1, 0);
    const int err = ::WSAGetLastError();
    EXPECT_EQ(ret, SOCKET_ERROR);
    EXPECT_EQ(err, WSAEWOULDBLOCK);
  }
}

// A closed pair leaves no connection in TIME_WAIT, which would hold an ephemeral port of the loopback for minutes:
// servers started and stopped in a loop ran out of them, and failed to create their pairs.
TEST_F(LocalSocketPairTest, BothEndsCloseAbortively) {
  for (const NativeHandle fd : {_readFd.fd(), _writeFd.fd()}) {
    linger lingerOpt{};
    int len = sizeof(lingerOpt);
    ASSERT_EQ(::getsockopt(fd, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&lingerOpt), &len), 0);
    EXPECT_NE(lingerOpt.l_onoff, 0);
    EXPECT_EQ(lingerOpt.l_linger, 0);
  }
}

}  // namespace

}  // namespace aeronet
