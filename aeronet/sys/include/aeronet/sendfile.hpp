#pragma once

#include <cstddef>
#include <cstdint>

#include "aeronet/native-handle.hpp"

namespace aeronet {

// Platform-abstracted sendfile.
// Transfers up to `count` bytes from file descriptor `inFd` (at `offset`)
// to socket `outFd`.  On success, `offset` is advanced by the number of
// bytes actually sent.
//
// Returns the number of bytes transferred (>= 0, 0 at the end of the file)
// or -1 on error (errno set).  On a non-blocking socket, it never waits for
// the peer to read: it fails with a "would block" error once the socket is
// full.
//
// Linux  : wraps sendfile(2) with its native signature.
// macOS  : wraps sendfile(2) with the macOS signature (arguments reversed,
//          len is in/out).
// Windows: reads the file into a buffer of the thread, then sends it, at most
//          kMaxSendSize bytes per call: TransmitFile would wait for the peer.
//          `fileFd` is a CRT file descriptor (from _open / open).
int64_t Sendfile(NativeHandle outFd, int fileFd, std::size_t& offset, std::size_t count);

}  // namespace aeronet
