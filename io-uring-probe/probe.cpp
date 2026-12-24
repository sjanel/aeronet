// io_uring stage 0 probe (throwaway): a one-thread HTTP/1.1 ping server, epoll against ring variants.
//
//   epoll       edge-triggered epoll, recv() + send(), accept4() with the peer address, no epoll_ctl(DEL) before close()
//   uring       ring wait, single-shot ring recv (provided buffers, copied out), send(), multishot accept + getpeername()
//   uring-acc4  same, but accept4() on readiness of the listener (the accept path of stage 1)
//   uring-mrecv same as uring, with multishot recv
//   uring-send  same as uring, with ring sends
//
// Usage: probe <mode> <port> [work ns per request]    or: probe check
#include <arpa/inet.h>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace {

constexpr std::string_view kKeepAlive =
    "HTTP/1.1 200 OK\r\nserver: probe\r\ncontent-type: text/plain\r\ndate: Tue, 10 Nov 2026 00:00:00 GMT\r\n"
    "content-length: 4\r\n\r\npong";
constexpr std::string_view kClose =
    "HTTP/1.1 200 OK\r\nserver: probe\r\ncontent-type: text/plain\r\ndate: Tue, 10 Nov 2026 00:00:00 GMT\r\n"
    "connection: close\r\ncontent-length: 4\r\n\r\npong";

constexpr unsigned kRingFlags =
    IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CQSIZE;
constexpr unsigned kNbBufs = 1024;
constexpr unsigned kBufSize = 4096;

volatile sig_atomic_t gStop = 0;
uint64_t gWorkIterations = 0;
uint64_t gEnobufs = 0;

void Work(uint64_t iterations) {
  for (uint64_t i = 0; i < iterations; ++i) {
    asm volatile("" : : "r"(i));
  }
}

void CalibrateWork(uint64_t ns) {
  static constexpr uint64_t kIterations = 200'000'000;
  const auto start = std::chrono::steady_clock::now();
  Work(kIterations);
  const auto elapsed = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
  gWorkIterations = static_cast<uint64_t>(static_cast<double>(ns) * kIterations / elapsed);
}

int MakeListener(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 4096) != 0) {
    perror("bind/listen");
    exit(1);
  }
  return fd;
}

// The response to the (whole) requests of data: wrk does not pipeline.
std::string_view Handle(std::string_view data) {
  if (!data.ends_with("\r\n\r\n")) {
    fprintf(stderr, "partial request of %zu bytes\n", data.size());
    exit(3);
  }
  Work(gWorkIterations);
  return data.contains("Connection: close") ? kClose : kKeepAlive;
}

void RunEpoll(int listenFd) {
  const int epollFd = ::epoll_create1(EPOLL_CLOEXEC);
  epoll_event listenEvent{EPOLLIN, {.fd = listenFd}};
  ::epoll_ctl(epollFd, EPOLL_CTL_ADD, listenFd, &listenEvent);
  std::vector<epoll_event> events(1024);
  std::vector<char> buf(kBufSize);
  while (gStop == 0) {
    const int nbEvents = ::epoll_wait(epollFd, events.data(), static_cast<int>(events.size()), 500);
    for (int i = 0; i < nbEvents; ++i) {
      const int fd = events[static_cast<std::size_t>(i)].data.fd;
      if (fd == listenFd) {
        while (true) {
          sockaddr_storage peer;
          socklen_t peerLen = sizeof(peer);
          const int cnxFd =
              ::accept4(listenFd, reinterpret_cast<sockaddr*>(&peer), &peerLen, SOCK_NONBLOCK | SOCK_CLOEXEC);
          if (cnxFd < 0) {
            break;
          }
          epoll_event event{EPOLLIN | EPOLLRDHUP | EPOLLET, {.fd = cnxFd}};
          ::epoll_ctl(epollFd, EPOLL_CTL_ADD, cnxFd, &event);
        }
        continue;
      }
      const ssize_t nbRead = ::recv(fd, buf.data(), buf.size(), 0);
      if (nbRead <= 0) {
        if (nbRead == 0 || errno != EAGAIN) {
          ::close(fd);
        }
        continue;
      }
      const std::string_view response = Handle({buf.data(), static_cast<std::size_t>(nbRead)});
      ::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
      if (response.data() == kClose.data()) {
        ::close(fd);
      }
    }
  }
}

struct RingOptions {
  bool multishotAccept = true;
  bool multishotRecv = false;
  bool ringSend = false;
};

enum class Op : uint8_t { Accept, Recv, Send, Cancel };

uint64_t Token(Op op, int fd) { return (static_cast<uint64_t>(op) << 32U) | static_cast<uint32_t>(fd); }

void RunRing(int listenFd, RingOptions options) {
  io_uring ring;
  io_uring_params params{};
  params.flags = kRingFlags;
  params.cq_entries = 8192;
  int ret = io_uring_queue_init_params(2048, &ring, &params);
  if (ret < 0) {
    fprintf(stderr, "io_uring setup: %s\n", strerror(-ret));
    exit(2);
  }
  io_uring_register_ring_fd(&ring);
  io_uring_buf_ring* bufRing = io_uring_setup_buf_ring(&ring, kNbBufs, 0, 0, &ret);
  if (bufRing == nullptr) {
    fprintf(stderr, "provided buffer ring: %s\n", strerror(-ret));
    exit(2);
  }
  auto* bufs = static_cast<char*>(aligned_alloc(4096, std::size_t{kNbBufs} * kBufSize));
  const int bufMask = io_uring_buf_ring_mask(kNbBufs);
  for (unsigned i = 0; i < kNbBufs; ++i) {
    io_uring_buf_ring_add(bufRing, bufs + std::size_t{i} * kBufSize, kBufSize, static_cast<unsigned short>(i), bufMask,
                          static_cast<int>(i));
  }
  io_uring_buf_ring_advance(bufRing, static_cast<int>(kNbBufs));

  const auto getSqe = [&ring]() {
    io_uring_sqe* sqe = io_uring_get_sqe(&ring);
    if (sqe == nullptr) {
      io_uring_submit(&ring);
      sqe = io_uring_get_sqe(&ring);
    }
    return sqe;
  };
  const auto armRecv = [&](int fd, bool pollFirst) {
    io_uring_sqe* sqe = getSqe();
    if (options.multishotRecv) {
      io_uring_prep_recv_multishot(sqe, fd, nullptr, 0, 0);
    } else {
      io_uring_prep_recv(sqe, fd, nullptr, 0, 0);
      if (pollFirst) {
        sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
      }
    }
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = 0;
    sqe->user_data = Token(Op::Recv, fd);
  };
  const auto armAccept = [&]() {
    io_uring_sqe* sqe = getSqe();
    if (options.multishotAccept) {
      io_uring_prep_multishot_accept(sqe, listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    } else {
      io_uring_prep_poll_multishot(sqe, listenFd, POLLIN);
    }
    sqe->user_data = Token(Op::Accept, listenFd);
  };
  armAccept();

  std::vector<char> buf(kBufSize);
  while (gStop == 0) {
    __kernel_timespec timeout{0, 500'000'000};
    io_uring_cqe* cqe = nullptr;
    io_uring_submit_and_wait_timeout(&ring, &cqe, 1, &timeout, nullptr);

    unsigned head;
    unsigned nbCqes = 0;
    int nbRecycled = 0;
    io_uring_for_each_cqe(&ring, head, cqe) {
      ++nbCqes;
      const Op op = static_cast<Op>(cqe->user_data >> 32U);
      const int fd = static_cast<int>(cqe->user_data & 0xFFFFFFFFU);
      const int res = cqe->res;
      const bool more = (cqe->flags & IORING_CQE_F_MORE) != 0;
      if (op == Op::Send || op == Op::Cancel) {
        continue;
      }
      if (op == Op::Accept) {
        sockaddr_storage peer;
        socklen_t peerLen = sizeof(peer);
        if (!options.multishotAccept) {
          while (true) {
            peerLen = sizeof(peer);
            const int cnxFd =
                ::accept4(listenFd, reinterpret_cast<sockaddr*>(&peer), &peerLen, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cnxFd < 0) {
              break;
            }
            armRecv(cnxFd, false);
          }
        } else if (res >= 0) {
          ::getpeername(res, reinterpret_cast<sockaddr*>(&peer), &peerLen);
          armRecv(res, false);
        }
        if (!more) {
          armAccept();
        }
        continue;
      }
      if (res <= 0) {
        if (res == -ENOBUFS) {
          ++gEnobufs;
          armRecv(fd, false);
        } else if (res != -ECANCELED) {
          ::close(fd);
        }
        continue;
      }
      const unsigned bufId = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
      char* provided = bufs + std::size_t{bufId} * kBufSize;
      memcpy(buf.data(), provided, static_cast<std::size_t>(res));
      io_uring_buf_ring_add(bufRing, provided, kBufSize, static_cast<unsigned short>(bufId), bufMask, nbRecycled++);

      const std::string_view response = Handle({buf.data(), static_cast<std::size_t>(res)});
      const bool closing = response.data() == kClose.data();
      if (options.ringSend) {
        io_uring_sqe* sqe = getSqe();
        io_uring_prep_send(sqe, fd, response.data(), response.size(), MSG_NOSIGNAL | MSG_WAITALL);
        sqe->user_data = Token(Op::Send, fd);
        if (closing) {
          sqe->flags |= IOSQE_IO_LINK;
          sqe = getSqe();
          io_uring_prep_close(sqe, fd);
          sqe->user_data = Token(Op::Cancel, fd);
        }
      } else {
        ::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
      }
      if (closing) {
        if (more) {  // multishot recv: the socket would outlive its close
          io_uring_sqe* sqe = getSqe();
          io_uring_prep_cancel64(sqe, Token(Op::Recv, fd), 0);
          sqe->user_data = Token(Op::Cancel, fd);
          io_uring_submit(&ring);
        }
        if (!options.ringSend) {
          ::close(fd);
        }
      } else if (!more) {
        armRecv(fd, (cqe->flags & IORING_CQE_F_SOCK_NONEMPTY) == 0);
      }
    }
    io_uring_buf_ring_advance(bufRing, nbRecycled);
    io_uring_cq_advance(&ring, nbCqes);
  }
  io_uring_queue_exit(&ring);
}

int Check() {
  io_uring ring;
  io_uring_params params{};
  params.flags = kRingFlags;
  params.cq_entries = 64;
  int ret = io_uring_queue_init_params(32, &ring, &params);
  printf("io_uring_setup(SINGLE_ISSUER | DEFER_TASKRUN): %s", ret == 0 ? "ok" : strerror(-ret));
  if (ret == 0) {
    printf(", features 0x%x", params.features);
    io_uring_buf_ring* bufRing = io_uring_setup_buf_ring(&ring, 8, 0, 0, &ret);
    printf(", provided buffer ring: %s", bufRing != nullptr ? "ok" : strerror(-ret));
    io_uring_queue_exit(&ring);
  }
  printf("\n");
  return 0;
}

void OnSignal(int) { gStop = 1; }

}  // namespace

int main(int argc, char** argv) {
  const std::string_view mode = argc > 1 ? argv[1] : "";
  if (mode == "check") {
    return Check();
  }
  if (argc < 3) {
    fprintf(stderr, "usage: %s <mode> <port> [work ns]\n", argv[0]);
    return 1;
  }
  CalibrateWork(argc > 3 ? strtoull(argv[3], nullptr, 10) : 0);
  signal(SIGTERM, OnSignal);
  const int listenFd = MakeListener(static_cast<uint16_t>(atoi(argv[2])));
  if (mode == "epoll") {
    RunEpoll(listenFd);
  } else if (mode == "uring") {
    RunRing(listenFd, {});
  } else if (mode == "uring-acc4") {
    RunRing(listenFd, {.multishotAccept = false});
  } else if (mode == "uring-mrecv") {
    RunRing(listenFd, {.multishotRecv = true});
  } else if (mode == "uring-send") {
    RunRing(listenFd, {.ringSend = true});
  } else {
    fprintf(stderr, "unknown mode\n");
    return 1;
  }
  if (gEnobufs != 0) {
    fprintf(stderr, "%s: %lu recv without provided buffer\n", argv[1], static_cast<unsigned long>(gEnobufs));
  }
  return 0;
}
