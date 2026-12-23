#pragma once

#include <cstdint>

namespace aeronet {

enum class TcpNoDelayMode : std::uint8_t {
  // Enabled with TLS and for HTTP/2, disabled otherwise (cleartext HTTP/1.1). OpenSSL writes each TLS record on its
  // own: with Nagle's algorithm, the last partial segment of a record waits for the acknowledgment of the previous one
  // (up to 40 ms with delayed acknowledgments), for the first response of each connection and for each response of
  // several records. So does an HTTP/2 response after the WINDOW_UPDATE frames sent while its request body was
  // received. A cleartext HTTP/1.1 response usually takes a single write (head and body gathered, a small file read
  // with its head, see HttpServerConfig::inlineFileThresholdBytes).
  Auto,

  // Always disable TCP_NODELAY (enable Nagle).
  Disabled,

  // Always enable TCP_NODELAY (disable Nagle).
  Enabled,
};

}
