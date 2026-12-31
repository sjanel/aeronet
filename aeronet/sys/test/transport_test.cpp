#include "aeronet/transport.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/file.hpp"
#include "aeronet/system-error.hpp"

#define AERONET_WANT_READ_WRITE_OVERRIDES
#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES

#include "aeronet/base-fd.hpp"
#include "aeronet/sigpipe-test-helpers.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/zerocopy.hpp"

#ifdef AERONET_POSIX
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace aeronet {

TEST(TransportTest, ReadReturnsErrorWhenFdIsInvalid) {
  PlainTransport plainTransport(-1);  // invalid fd -> read should fail with EBADF
  char buf[16];
  const auto res = plainTransport.read(buf, sizeof(buf));
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::Error);
}

TEST(TransportTest, WriteReturnsErrorWhenFdIsInvalid) {
  PlainTransport plainTransport(-1);  // invalid fd -> write should fail with EBADF
  const auto res = plainTransport.write("hello");
  // When a fatal error occurs the implementation leaves bytesProcessed
  // at the amount written so far (0) and sets want to Error.
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::Error);
}

TEST(PlainTransport, ReadHandlesEINTRAndEAGAIN) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // Install actions: error::kInterrupted, error::kWouldBlock, then error::kWouldBlock, then success
  test::SetReadActions(
      readFd, {IoAction{-1, error::kInterrupted}, IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});

  PlainTransport transport(readFd);
  char buf[8]{};

  // First call: error::kInterrupted -> ReadReady
  auto r1 = transport.read(buf, sizeof(buf));
  EXPECT_EQ(r1.bytesProcessed, 0U);
  EXPECT_EQ(r1.want, TransportHint::ReadReady);

  // Second call: error::kWouldBlock -> ReadReady
  auto r2 = transport.read(buf, sizeof(buf));
  EXPECT_EQ(r2.bytesProcessed, 0U);
  EXPECT_EQ(r2.want, TransportHint::ReadReady);

  // Third call: error::kWouldBlock -> ReadReady
  auto r3 = transport.read(buf, sizeof(buf));
  EXPECT_EQ(r3.bytesProcessed, 0U);
  EXPECT_EQ(r3.want, TransportHint::ReadReady);

  // Write data to pipe for successful read
  const char* msg = "test";
  ASSERT_EQ(::write(writeFd, msg, 4), 4);

  // Fourth call: success, reads real data
  auto r4 = transport.read(buf, sizeof(buf));
  EXPECT_EQ(r4.bytesProcessed, 4U);
  EXPECT_EQ(r4.want, TransportHint::None);
  EXPECT_EQ(std::memcmp(buf, msg, 4), 0);
}

TEST(PlainTransport, WriteHandlesEAGAINAndSuccess) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // Simulate: error::kInterrupted (retried internally), EAGAIN, EWOULDBLOCK, then success
  test::SetWriteActions(
      writeFd, {IoAction{-1, error::kInterrupted}, IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});

  PlainTransport transport(writeFd);
  std::string_view data("foobar");

  // First write: error::kInterrupted is retried internally, then hits error::kWouldBlock -> WriteReady with 0 bytes
  // written
  auto w1 = transport.write(data);
  EXPECT_EQ(w1.bytesProcessed, 0U);
  EXPECT_EQ(w1.want, TransportHint::WriteReady);

  // Second write: error::kWouldBlock -> WriteReady
  auto w2 = transport.write(data);
  EXPECT_EQ(w2.bytesProcessed, 0U);
  EXPECT_EQ(w2.want, TransportHint::WriteReady);

  // Third write: success (real write to pipe)
  auto w3 = transport.write(data);
  EXPECT_EQ(w3.bytesProcessed, 6U);
  EXPECT_EQ(w3.want, TransportHint::None);

  // Verify data was written
  char buf[8]{};
  ASSERT_EQ(::read(readFd, buf, sizeof(buf)), 6);
  EXPECT_EQ(std::memcmp(buf, data.data(), 6), 0);
}

TEST(PlainTransport, TwoBufWriteReturnsEarlyWhenSendmsgNeedsRetry) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // Simulate sendmsg returning EAGAIN -> caller should
  // receive a result with want != None and no data written.
  test::SetSendmsgActions(writeFd, {IoAction{-1, error::kWouldBlock}});

  PlainTransport transport(writeFd);
  std::string_view head("HEAD");
  std::string_view body("BODY-BODY");

  auto res = transport.write(head, body);
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::WriteReady);
}

TEST(PlainTransport, TwoBufWriteReturnsEarlyWhenSendmsgReturnsZero) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // POSIX/Winsock don't define sendmsg()/WSASend() returning 0 for a non-empty
  // request as a normal "would block" outcome (that's -1/EAGAIN instead), but
  // the implementation guards against it defensively. Locks in that the guard
  // returns immediately rather than re-issuing sendmsg() forever: only one
  // action is registered, so a regression that removes the early return would
  // make this test fail loudly instead of hanging.
  test::SetSendmsgActions(writeFd, {IoAction{0, 0}});

  PlainTransport transport(writeFd);
  std::string_view head("HEAD");
  std::string_view body("BODY-BODY");

  auto res = transport.write(head, body);
  EXPECT_EQ(res.bytesProcessed, 0U);
  // Current implementation leaves `want` at its default (None) in this branch.
  EXPECT_EQ(res.want, TransportHint::None);
}

TEST(PlainTransport, GatherWriteReturnsEarlyOnZeroWriteAfterPartialBatch) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // First sendmsg call reports a partial write (6 of 12 bytes), second returns 0.
  // Verifies bytesProcessed accumulated from the partial write is preserved,
  // and that the 0-return does not trigger another sendmsg call.
  test::SetSendmsgActions(writeFd, {IoAction{6, 0}, IoAction{0, 0}});

  PlainTransport transport(writeFd);
  const std::string_view fragments[]{"HEAD", "BODY", "TAIL"};

  const auto result = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(result.bytesProcessed, 6U);
  EXPECT_EQ(result.want, TransportHint::None);
}

TEST(PlainTransport, TwoBufWriteUsesSendmsgSuccessfully) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  PlainTransport transport(writeFd);
  std::string_view head("HEAD");
  std::string_view body("BODY");

  // Write both buffers with a single sendmsg
  auto res = transport.write(head, body);
  EXPECT_EQ(res.bytesProcessed, head.size() + body.size());
  EXPECT_EQ(res.want, TransportHint::None);

  // Read back and verify data was written correctly as one contiguous write
  char buf[16]{};
  ASSERT_EQ(::read(readFd, buf, sizeof(buf)), static_cast<int64_t>(head.size() + body.size()));
  EXPECT_EQ(std::string_view(buf, head.size() + body.size()), "HEADBODY");
}

TEST(PlainTransport, TwoBufWriteHandlesPartialWrite) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  PlainTransport transport(writeFd);
  std::string_view head("HEAD");
  std::string_view body("BODY-DATA");

  // Simulate partial write: only 2 bytes on first call, then EAGAIN
  // This tests that partial progress is correctly reported
  test::SetSendmsgActions(writeFd, {IoAction{2, 0}, IoAction{-1, error::kWouldBlock}});

  auto res = transport.write(head, body);
  EXPECT_EQ(res.bytesProcessed, 2U);
  EXPECT_EQ(res.want, TransportHint::WriteReady);
}

TEST(PlainTransport, GatherWriteUsesSendmsgForAllFragments) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  PlainTransport transport(fds[1]);
  const std::string_view fragments[]{"HEAD", "", "BODY", "TAIL"};

  const auto result = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(result.bytesProcessed, 12U);
  EXPECT_EQ(result.want, TransportHint::None);

  char received[16]{};
  const auto bytesRead = ::read(fds[0], received, std::size(received));
  ASSERT_EQ(bytesRead, 12);
  EXPECT_EQ(std::string_view(received, 12), "HEADBODYTAIL");
}

TEST(PlainTransport, GatherWriteProcessesMoreThanOneSystemBatch) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  PlainTransport transport(fds[1]);
  std::string_view fragments[70];
  std::ranges::fill(fragments, "x");

  const auto result = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(result.bytesProcessed, std::size(fragments));
  EXPECT_EQ(result.want, TransportHint::None);

  char received[70]{};
  const auto bytesRead = ::read(fds[0], received, std::size(received));
  ASSERT_EQ(bytesRead, static_cast<int64_t>(std::size(received)));
  EXPECT_TRUE(std::ranges::all_of(received, [](char ch) { return ch == 'x'; }));
}

TEST(PlainTransport, GatherWriteTracksPartialProgressAcrossFragments) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  test::SetSendmsgActions(fds[1], {IoAction{6, 0}, IoAction{-1, error::kWouldBlock}});

  PlainTransport transport(fds[1]);
  const std::string_view fragments[]{"HEAD", "BODY", "TAIL"};

  const auto result = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(result.bytesProcessed, 6U);
  EXPECT_EQ(result.want, TransportHint::WriteReady);
}

TEST(PlainTransport, GatherWriteResumesAfterEveryPartialWrite) {
  static constexpr std::string_view kFragments[]{"HEAD", "", "BODY!", "TAIL"};
  static constexpr std::string_view kExpected = "HEADBODY!TAIL";
  for (std::size_t nbWritten = 1; nbWritten < kExpected.size(); ++nbWritten) {
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    BaseFd readFdGuard(fds[0]);
    BaseFd writeFdGuard(fds[1]);

    // The first sendmsg() pretends to have written nbWritten bytes, ending anywhere in the fragments.
    test::SetSendmsgActions(fds[1], {IoAction{static_cast<int64_t>(nbWritten), 0}});

    PlainTransport transport(fds[1]);
    const auto result = transport.write(std::span<const std::string_view>(kFragments));
    EXPECT_EQ(result.bytesProcessed, kExpected.size()) << nbWritten;
    EXPECT_EQ(result.want, TransportHint::None) << nbWritten;

    // The next calls really write the rest.
    char received[kExpected.size()];
    const auto nbRead = ::read(fds[0], received, std::size(received));
    ASSERT_GE(nbRead, 0) << nbWritten;
    EXPECT_EQ(std::string_view(received, static_cast<std::size_t>(nbRead)), kExpected.substr(nbWritten)) << nbWritten;
  }
}

TEST(PlainTransport, GatherWriteStopsInTheSecondBatch) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  // 70 fragments make a batch of 64, fully written, then one of 6, written in part.
  test::SetSendmsgActions(fds[1], {IoAction{64, 0}, IoAction{2, 0}, IoAction{-1, error::kWouldBlock}});

  PlainTransport transport(fds[1]);
  std::string_view fragments[70];
  std::ranges::fill(fragments, "x");

  const auto result = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(result.bytesProcessed, 66U);
  EXPECT_EQ(result.want, TransportHint::WriteReady);
  EXPECT_EQ(test::g_sendmsg_actions.size(fds[1]), 0U);
}

// Fragments much larger than the send buffer of the socket: the caller resumes from bytesProcessed at each write.
TEST(PlainTransport, GatherWriteOfLargeFragmentsArrivesInOrder) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  std::string expected(2UL * 1024 * 1024, '\0');
  for (std::size_t pos = 0; pos < expected.size(); ++pos) {
    expected[pos] = static_cast<char>('a' + (pos % 23));
  }

  PlainTransport transport(fds[1]);
  std::string received;
  std::string readBuf(256UL * 1024, '\0');
  std::size_t nbWritten = 0;
  while (received.size() < expected.size()) {
    if (nbWritten < expected.size()) {
      const std::string_view rest = std::string_view(expected).substr(nbWritten);
      const std::string_view fragments[]{
          rest.substr(0, rest.size() / 3),
          rest.substr(rest.size() / 3, rest.size() / 2),
          rest.substr((rest.size() / 3) + (rest.size() / 2)),
      };
      const auto result = transport.write(std::span<const std::string_view>(fragments));
      ASSERT_NE(result.want, TransportHint::Error);
      ASSERT_EQ(result.want == TransportHint::None, result.bytesProcessed == rest.size());
      nbWritten += result.bytesProcessed;
    }
    const auto nbRead = ::read(fds[0], readBuf.data(), readBuf.size());
    ASSERT_GT(nbRead, 0);
    received.append(readBuf.data(), static_cast<std::size_t>(nbRead));
  }
  EXPECT_EQ(nbWritten, expected.size());
  EXPECT_TRUE(received == expected);
}

#ifdef AERONET_LINUX
// Writing to a connection the peer has closed must report an error and never raise SIGPIPE, whose default action
// terminates the process: the plain transport sends with MSG_NOSIGNAL, and blocks the signal around sendfile().
TEST(PlainTransport, WritesToClosedPeerFailWithoutSigpipe) {
  test::DefaultSigpipeScope sigpipeScope;

  const std::string_view fragments[]{"HEAD", "BODY", "TAIL"};
  test::ScopedTempDir tmpDir("aeronet-transport-closed-peer");
  test::ScopedTempFile tmp(tmpDir, std::string_view{"payload"});
  const File file(tmp.filePath().string());
  ASSERT_TRUE(static_cast<bool>(file));
  for (int writePath = 0; writePath < 4; ++writePath) {
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    BaseFd writeFdGuard(fds[1]);
    ::close(fds[0]);

    PlainTransport transport(fds[1]);
    TransportResult result;
    if (writePath == 0) {
      result = transport.write("data");
    } else if (writePath == 1) {
      result = transport.write("head", "body");
    } else if (writePath == 2) {
      result = transport.write(std::span<const std::string_view>(fragments));
    } else {
      std::size_t offset = 0;
      result = transport.sendFile(file, offset, file.size());
    }
    EXPECT_EQ(LastSystemError(), error::kBrokenPipe) << writePath;
    EXPECT_EQ(result.bytesProcessed, 0U) << writePath;
    EXPECT_EQ(result.want, TransportHint::Error) << writePath;
  }
}
#endif

namespace {

// A minimal custom backend that provides only read/write, so Transport supplies the default capabilities.
class BaseDefaultsTransport final : public TransportBackend<BaseDefaultsTransport> {
 public:
  static TransportResult read(char* /*buf*/, std::size_t /*len*/) { return {0, TransportHint::None}; }

  static TransportResult write(std::string_view /*data*/) { return {0, TransportHint::None}; }
};

class OrderedDefaultsTransport final : public TransportBackend<OrderedDefaultsTransport> {
 public:
  explicit OrderedDefaultsTransport(bool shortFirstWrite) : _shortFirstWrite(shortFirstWrite) {}

  static TransportResult read(char* /*buf*/, std::size_t /*len*/) { return {0, TransportHint::None}; }

  TransportResult write(std::string_view data) {
    const std::size_t written =
        _shortFirstWrite && _writeCalls == 0 ? std::min<std::size_t>(2, data.size()) : data.size();
    _written.append(data.substr(0, written));
    ++_writeCalls;
    return {written, TransportHint::None};
  }

  [[nodiscard]] std::string_view written() const noexcept { return _written; }
  [[nodiscard]] std::size_t writeCalls() const noexcept { return _writeCalls; }

 private:
  std::string _written;
  std::size_t _writeCalls{0};
  bool _shortFirstWrite;
};

class CountingTransportBackend final : public TransportBackend<CountingTransportBackend> {
 public:
  explicit CountingTransportBackend(std::size_t& destructions) : _destructions(destructions) {}

  ~CountingTransportBackend() { ++_destructions; }

  static TransportResult read(char* /*buf*/, std::size_t /*len*/) { return {1, TransportHint::None}; }
  static TransportResult write(std::string_view data) { return {data.size(), TransportHint::None}; }

 private:
  std::size_t& _destructions;
};

class CapabilityTransportBackend final : public TransportBackend<CapabilityTransportBackend> {
 public:
  static TransportResult read(char* /*buf*/, std::size_t len) { return {len, TransportHint::None}; }
  static TransportResult write(std::string_view data) { return {data.size(), TransportHint::None}; }

  static TransportResult write(std::string_view firstBuf, std::string_view secondBuf) {
    return {firstBuf.size() + secondBuf.size(), TransportHint::None};
  }

  static TransportResult write(std::span<const std::string_view> buffers) {
    std::size_t size = 0;
    for (const std::string_view buffer : buffers) {
      size += buffer.size();
    }
    return {size, TransportHint::None};
  }

  static TransportResult sendFile(const File& /*file*/, std::size_t& offset, std::size_t count) {
    offset += count;
    return {count, TransportHint::None};
  }

  static bool supportsSendfile() noexcept { return true; }
  static bool handshakeDone() noexcept { return false; }
  static bool hasPendingReadData() noexcept { return true; }
};
}  // namespace

static_assert(!std::is_polymorphic_v<Transport>);
static_assert(!std::is_polymorphic_v<PlainTransport>);
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(Transport) == 3 * sizeof(void*));
#endif
// The zerocopy send tracking lives inline in the plain transport, without growing Transport.
static_assert(sizeof(PlainTransport) == sizeof(SocketTransportState) + sizeof(ZeroCopyState));

TEST(TransportTest, DefaultTransportIsEmpty) {
  Transport transport;
  EXPECT_FALSE(transport);
  EXPECT_EQ(transport.kind(), TransportKind::Empty);
  EXPECT_EQ(transport.get<PlainTransport>(), nullptr);
  EXPECT_EQ(transport.get<BaseDefaultsTransport>(), nullptr);
  EXPECT_FALSE(transport.isPlain());
  EXPECT_FALSE(transport.isTls());
}

TEST(TransportTest, SelfOperatorEqualDoesNothing) {
  Transport transport;
  auto& self = transport;
  self = std::move(transport);
  EXPECT_FALSE(self);
  EXPECT_EQ(self.kind(), TransportKind::Empty);
}

TEST(TransportTest, InlinePlainTransportMovesAndLeavesSourceEmpty) {
  Transport transport(-1);

  EXPECT_EQ(transport.kind(), TransportKind::Plain);
  EXPECT_TRUE(transport.isPlain());
  EXPECT_FALSE(transport.isTls());
  EXPECT_NE(transport.get<PlainTransport>(), nullptr);

  Transport moved(std::move(transport));
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(transport);
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(transport.kind(), TransportKind::Empty);
  EXPECT_NE(moved.get<PlainTransport>(), nullptr);
  moved.reset();
  EXPECT_FALSE(moved);
}

TEST(TransportTest, ErasedCustomOwnershipAndBorrowingRespectLifetime) {
  std::size_t destructions = 0;
  CountingTransportBackend borrowedBackend(destructions);
  {
    Transport borrowed = Transport::Borrow(borrowedBackend);
    EXPECT_EQ(borrowed.kind(), TransportKind::Custom);
    EXPECT_FALSE(borrowed.isPlain());
    EXPECT_FALSE(borrowed.isTls());
    EXPECT_EQ(borrowed.get<CountingTransportBackend>(), &borrowedBackend);
    const Transport& constBorrowed = borrowed;
    EXPECT_EQ(constBorrowed.get<CountingTransportBackend>(), &borrowedBackend);
    EXPECT_EQ(borrowed.get<BaseDefaultsTransport>(), nullptr);
    EXPECT_EQ(borrowed.get<PlainTransport>(), nullptr);
    EXPECT_EQ(borrowed.write("abc").bytesProcessed, 3U);
    borrowed.reset();
    EXPECT_FALSE(borrowed);
    EXPECT_EQ(destructions, 0U);
  }
  EXPECT_EQ(destructions, 0U);

  {
    Transport owned(std::make_unique<CountingTransportBackend>(destructions));
    EXPECT_EQ(owned.kind(), TransportKind::Custom);
    owned.reset();
    EXPECT_FALSE(owned);
    EXPECT_EQ(destructions, 1U);
  }
  EXPECT_EQ(destructions, 1U);
}

TEST(TransportTest, MoveAssignmentReleasesThePreviousOwnedBackend) {
  std::size_t destructions = 0;
  Transport source(std::make_unique<CountingTransportBackend>(destructions));
  Transport destination(std::make_unique<CountingTransportBackend>(destructions));

  destination = std::move(source);
  EXPECT_FALSE(source);  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(destructions, 1U);

  destination.reset();
  EXPECT_EQ(destructions, 2U);
}

TEST(TransportTest, BaseTransportDoesNotSupportSendfile) {
  BaseDefaultsTransport backend;
  Transport transport = Transport::Borrow(backend);
  char buf{};
  EXPECT_EQ(transport.read(&buf, 1).bytesProcessed, 0U);
  EXPECT_TRUE(transport.handshakeDone());
  EXPECT_FALSE(transport.hasPendingReadData());
  EXPECT_FALSE(transport.supportsSendfile());
  File file;  // ignored by the default sendFile()
  std::size_t offset = 0;
  const auto res = transport.sendFile(file, offset, 0);
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::Error);

  const auto writeResult = transport.write("HEAD", "BODY");
  EXPECT_EQ(writeResult.bytesProcessed, 0U);
  EXPECT_EQ(writeResult.want, TransportHint::None);
}

TEST(TransportTest, CustomBackendDispatchesProvidedOperations) {
  CapabilityTransportBackend backend;
  Transport transport = Transport::Borrow(backend);
  char buf{};
  EXPECT_EQ(transport.read(&buf, 3).bytesProcessed, 3U);
  EXPECT_EQ(transport.write("abc").bytesProcessed, 3U);
  EXPECT_EQ(transport.write("HEAD", "BODY").bytesProcessed, 8U);

  const std::string_view fragments[]{"A", "", "BC"};
  EXPECT_EQ(transport.write(std::span<const std::string_view>(fragments)).bytesProcessed, 3U);
  EXPECT_TRUE(transport.supportsSendfile());
  EXPECT_FALSE(transport.handshakeDone());
  EXPECT_TRUE(transport.hasPendingReadData());

  File file;
  std::size_t offset = 2;
  EXPECT_EQ(transport.sendFile(file, offset, 5).bytesProcessed, 5U);
  EXPECT_EQ(offset, 7U);
}

TEST(TransportTest, GatherFallbackPreservesOrderingAndStopsOnShortWrite) {
  const std::string_view fragments[]{"HEAD", "", "BODY"};

  OrderedDefaultsTransport complete(false);
  Transport completeBase = Transport::Borrow(complete);
  const auto completeResult = completeBase.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(completeResult.bytesProcessed, 8U);
  EXPECT_EQ(completeResult.want, TransportHint::None);
  EXPECT_EQ(complete.written(), "HEADBODY");
  EXPECT_EQ(complete.writeCalls(), 2U);

  OrderedDefaultsTransport partial(true);
  Transport partialBase = Transport::Borrow(partial);
  const auto partialResult = partialBase.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(partialResult.bytesProcessed, 2U);
  EXPECT_EQ(partialResult.want, TransportHint::None);
  EXPECT_EQ(partial.written(), "HE");
  EXPECT_EQ(partial.writeCalls(), 1U);

  OrderedDefaultsTransport completePair(false);
  Transport completePairBase = Transport::Borrow(completePair);
  const auto completePairResult = completePairBase.write("HEAD", "BODY");
  EXPECT_EQ(completePairResult.bytesProcessed, 8U);
  EXPECT_EQ(completePairResult.want, TransportHint::None);
  EXPECT_EQ(completePair.written(), "HEADBODY");
  EXPECT_EQ(completePair.writeCalls(), 2U);

  OrderedDefaultsTransport partialPair(true);
  Transport partialPairBase = Transport::Borrow(partialPair);
  const auto partialPairResult = partialPairBase.write("HEAD", "BODY");
  EXPECT_EQ(partialPairResult.bytesProcessed, 2U);
  EXPECT_EQ(partialPairResult.want, TransportHint::None);
  EXPECT_EQ(partialPair.written(), "HE");
  EXPECT_EQ(partialPair.writeCalls(), 1U);
}

TEST(PlainTransport, SupportsSendfile) {
  Transport transport(-1);
  EXPECT_TRUE(transport.supportsSendfile());
  EXPECT_TRUE(transport.handshakeDone());
  EXPECT_FALSE(transport.hasPendingReadData());
  const PlainTransport* plain = transport.get<PlainTransport>();
  ASSERT_NE(plain, nullptr);
  EXPECT_FALSE(plain->zerocopy().pendingCompletions());
  EXPECT_EQ(plain->zerocopy().nextSeq(), 0U);
}

TEST(PlainTransport, SendFileTransfersFileToSocketPeer) {
  int sv[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  BaseFd sendFd(sv[0]);
  BaseFd peerFd(sv[1]);

  static constexpr std::string_view kPayload = "sendfile-unit-payload";
  test::ScopedTempDir tmpDir("aeronet-transport-sendfile");
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(static_cast<bool>(file));

  PlainTransport transport(sv[0]);
  std::size_t offset = 0;
  std::size_t remaining = file.size();
  while (remaining != 0) {
    const auto res = transport.sendFile(file, offset, remaining);
    ASSERT_EQ(res.want, TransportHint::None);
    ASSERT_GT(res.bytesProcessed, 0U);
    remaining -= res.bytesProcessed;
  }

  char buf[64]{};
  const auto nbRead = ::read(sv[1], buf, std::size(buf));
  ASSERT_EQ(nbRead, static_cast<int64_t>(kPayload.size()));
  EXPECT_EQ(std::string_view(buf, kPayload.size()), kPayload);
}

#ifdef AERONET_LINUX
// The end of a write announced as followed by another one is held for it, whatever its number of buffers.
TEST(PlainTransport, WriteBeforeMoreIsHeldUntilTheNextWrite) {
  const BaseFd listener(::socket(AF_INET, SOCK_STREAM, 0));
  const auto listenerFd = listener.fd();
  ASSERT_GT(listenerFd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t addrLen = sizeof(addr);
  auto* pAddr = reinterpret_cast<sockaddr*>(&addr);
  ASSERT_EQ(::bind(listenerFd, pAddr, addrLen), 0);
  ASSERT_EQ(::listen(listenerFd, 1), 0);
  ASSERT_EQ(::getsockname(listenerFd, pAddr, &addrLen), 0);
  const BaseFd client(::socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_EQ(::connect(client.fd(), pAddr, addrLen), 0);
  const BaseFd server(::accept(listenerFd, nullptr, nullptr));
  ASSERT_TRUE(server);

  PlainTransport transport(server.fd());
  static constexpr std::string_view kBuffers[]{"he", "ad"};
  char received[16];
  for (const std::size_t nbBuffers : {1UL, 2UL}) {
    const auto [written, want] = transport.writeBeforeMore(std::span(kBuffers, nbBuffers));
    EXPECT_EQ(written, 2 * nbBuffers);
    EXPECT_EQ(want, TransportHint::None);
    EXPECT_EQ(::recv(client.fd(), received, sizeof(received), MSG_DONTWAIT), -1) << "not held";

    EXPECT_EQ(transport.write("file").bytesProcessed, 4U);
    const auto nbReceived = ::recv(client.fd(), received, sizeof(received), 0);
    ASSERT_GT(nbReceived, 0);
    EXPECT_EQ(std::string_view(received, static_cast<std::size_t>(nbReceived)), nbBuffers == 1 ? "hefile" : "headfile");
  }
}
#endif

TEST(PlainTransport, SendFileReportsWriteReadyOnWouldBlockAndRetriesOnEINTR) {
  int sv[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  BaseFd sendFd(sv[0]);
  BaseFd peerFd(sv[1]);

  test::ScopedTempDir tmpDir("aeronet-transport-sendfile-wb");
  test::ScopedTempFile tmp(tmpDir, std::string_view{"payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(static_cast<bool>(file));

  PlainTransport transport(sv[0]);

  // A full send buffer surfaces as EAGAIN -> WriteReady with no progress.
  test::SetSendfileActions(sv[0], {IoAction{-1, error::kWouldBlock}});
  std::size_t offset = 0;
  auto res = transport.sendFile(file, offset, file.size());
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::WriteReady);

  // EINTR is retried internally, so the caller only observes the eventual success.
  test::SetSendfileActions(sv[0], {IoAction{-1, error::kInterrupted}, IoAction{4, 0}});
  auto res2 = transport.sendFile(file, offset, file.size());
  EXPECT_EQ(res2.bytesProcessed, 4U);
  EXPECT_EQ(res2.want, TransportHint::None);
}

TEST(PlainTransport, SendFileReportsErrorOnFatalFailureAndOnUnexpectedEof) {
  int sv[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
  BaseFd sendFd(sv[0]);
  BaseFd peerFd(sv[1]);

  test::ScopedTempDir tmpDir("aeronet-transport-sendfile-err");
  test::ScopedTempFile tmp(tmpDir, std::string_view{"payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(static_cast<bool>(file));

  PlainTransport transport(sv[0]);

  // A fatal error (peer reset / broken pipe) surfaces as Error.
  test::SetSendfileActions(sv[0], {IoAction{-1, error::kBrokenPipe}});
  std::size_t offset = 0;
  auto res = transport.sendFile(file, offset, file.size());
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::Error);

  // sendfile() returning 0 means the input file ended early (truncated) -> Error, never an infinite spin.
  test::SetSendfileActions(sv[0], {IoAction{0, 0}});
  auto res2 = transport.sendFile(file, offset, file.size());
  EXPECT_EQ(res2.bytesProcessed, 0U);
  EXPECT_EQ(res2.want, TransportHint::Error);
}

TEST(PlainTransport, TwoBufWriteRetriesOnEINTR) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  const int readFd = fds[0];
  const int writeFd = fds[1];

  BaseFd readFdGuard(readFd);
  BaseFd writeFdGuard(writeFd);

  // Simulate sendmsg first returning error::kInterrupted, then succeed writing full payload
  // We emulate this by installing actions: first (-1, error::kInterrupted), then (total_bytes, 0)
  const std::string_view head("HEAD");
  const std::string_view body("BODY");
  const int64_t total = static_cast<int64_t>(head.size() + body.size());
  test::SetSendmsgActions(writeFd, {IoAction{-1, error::kInterrupted}, IoAction{total, 0}});

  PlainTransport transport(writeFd);
  auto res = transport.write(head, body);

  // After error::kInterrupted the transport should retry internally and eventually report full write
  EXPECT_EQ(res.bytesProcessed, static_cast<std::size_t>(total));
  EXPECT_EQ(res.want, TransportHint::None);

  // Note: the test support overrides return synthetic success values and do not
  // actually copy data into the fd. We therefore only verify reported progress.
}

TEST(PlainTransport, TwoBufWriteWithEmptySecondBufferUsesSingleSend) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  PlainTransport transport(fds[1]);
  // A queued sendmsg failure must not be consumed: a single buffer is written with send().
  test::SetSendmsgActions(fds[1], {IoAction{-1, error::kBrokenPipe}});
  const auto res = transport.write("HEAD-AND-BODY", std::string_view{});
  EXPECT_EQ(res.bytesProcessed, 13U);
  EXPECT_EQ(res.want, TransportHint::None);
  EXPECT_EQ(test::g_sendmsg_actions.size(fds[1]), 1U);
  test::g_sendmsg_actions.reset();

  char received[16]{};
  ASSERT_EQ(::read(fds[0], received, std::size(received)), 13);
  EXPECT_EQ(std::string_view(received, 13), "HEAD-AND-BODY");

  // send() faults on the single buffer path are reported as for any other write.
  test::SetWriteActions(fds[1], {IoAction{4, 0}, IoAction{-1, error::kWouldBlock}});
  const auto partial = transport.write("HEAD-AND-BODY", std::string_view{});
  EXPECT_EQ(partial.bytesProcessed, 4U);
  EXPECT_EQ(partial.want, TransportHint::WriteReady);
}

TEST(PlainTransport, SingleBufferWriteStopsWhenSendReturnsZero) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  // send() never returns 0 for a non-empty request on a stream socket, but the loop must not spin on it.
  test::SetWriteActions(fds[1], {IoAction{3, 0}, IoAction{0, 0}});
  PlainTransport transport(fds[1]);
  const auto res = transport.write(std::string_view("payload"));
  EXPECT_EQ(res.bytesProcessed, 3U);
  EXPECT_EQ(res.want, TransportHint::None);
}

TEST(PlainTransport, GatherWriteWithSingleFragmentUsesSend) {
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd readFdGuard(fds[0]);
  BaseFd writeFdGuard(fds[1]);

  PlainTransport transport(fds[1]);
  // Empty fragments are skipped: a single remaining buffer is written with send(), not sendmsg().
  test::SetSendmsgActions(fds[1], {IoAction{-1, error::kBrokenPipe}});
  const std::string_view fragments[]{"", "FRAME", ""};
  const auto res = transport.write(std::span<const std::string_view>(fragments));
  EXPECT_EQ(res.bytesProcessed, 5U);
  EXPECT_EQ(res.want, TransportHint::None);
  EXPECT_EQ(test::g_sendmsg_actions.size(fds[1]), 1U);
  test::g_sendmsg_actions.reset();

  char received[8]{};
  ASSERT_EQ(::read(fds[0], received, std::size(received)), 5);
  EXPECT_EQ(std::string_view(received, 5), "FRAME");

  // After a partial sendmsg of two fragments, the single remaining part goes through send().
  test::SetSendmsgActions(fds[1], {IoAction{6, 0}});
  test::SetWriteActions(fds[1], {IoAction{-1, error::kWouldBlock}});
  const std::string_view twoFragments[]{"HEAD", "BODY"};
  const auto partial = transport.write(std::span<const std::string_view>(twoFragments));
  EXPECT_EQ(partial.bytesProcessed, 6U);
  EXPECT_EQ(partial.want, TransportHint::WriteReady);
}

}  // namespace aeronet
