#include "aeronet/tls-socket-bio.hpp"

#include <openssl/ssl.h>
#include <openssl/types.h>

#ifdef AERONET_LINUX
#include <openssl/bio.h>
#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <new>
#endif

namespace aeronet {

#ifdef AERONET_LINUX
namespace {

// Same as the write of the socket BIO of OpenSSL, with MSG_NOSIGNAL.
int SendNoSignal(BIO* bio, const char* data, int len) {
  const auto fd = static_cast<int>(reinterpret_cast<std::intptr_t>(::BIO_get_data(bio)));
  const auto nbSent = static_cast<int>(::send(fd, data, static_cast<std::size_t>(len), MSG_NOSIGNAL));
  BIO_clear_retry_flags(bio);
  if (nbSent <= 0 && ::BIO_sock_should_retry(nbSent) != 0) {
    BIO_set_retry_write(bio);
  }
  return nbSent;
}

// The only control operation that OpenSSL needs from it is the flush ending each handshake flight.
long ControlNoSignal([[maybe_unused]] BIO* bio, int oper, [[maybe_unused]] long larg, [[maybe_unused]] void* parg) {
  return oper == BIO_CTRL_FLUSH ? 1 : 0;
}

template <class T>
T* CheckAllocated(T* ptr) {
  if (ptr == nullptr) {
    throw std::bad_alloc();
  }
  return ptr;
}

BIO* NewNoSignalBio(int fd) {
  // Never freed: an UpgradedConnection of the user may be destroyed after the static objects.
  static const BIO_METHOD* const kMethod = [] {
    BIO_METHOD* pMethod = CheckAllocated(::BIO_meth_new(BIO_TYPE_SOURCE_SINK, "aeronet socket"));
    ::BIO_meth_set_write(pMethod, &SendNoSignal);
    ::BIO_meth_set_ctrl(pMethod, &ControlNoSignal);
    return pMethod;
  }();
  BIO* bio = CheckAllocated(::BIO_new(kMethod));
  ::BIO_set_data(bio, reinterpret_cast<void*>(std::intptr_t{fd}));  // NOLINT(performance-no-int-to-ptr)
  return bio;
}

}  // namespace

int SetNoSignalFd(SSL* ssl, int fd) {
  ::SSL_set0_wbio(ssl, NewNoSignalBio(fd));
  return ::SSL_set_rfd(ssl, fd);
}
#else
int SetNoSignalFd(SSL* ssl, int fd) { return ::SSL_set_fd(ssl, fd); }
#endif

}  // namespace aeronet
