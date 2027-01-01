#pragma once

#include <openssl/types.h>

namespace aeronet {

/// SSL_set_fd() for a connection without kTLS send. On Linux, its records are written by send() with MSG_NOSIGNAL: no
/// SIGPIPE once the peer reset the connection, and a cheaper system call than the write() of the socket BIO of OpenSSL.
/// Returns 1 on success, like SSL_set_fd(). Throws std::bad_alloc if the write BIO cannot be allocated.
int SetNoSignalFd(SSL* ssl, int fd);

}  // namespace aeronet
