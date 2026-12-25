#pragma once

#include <cstdint>

namespace aeronet {

enum class TcpNoDelayMode : std::uint8_t {
  // Lets aeronet choose: enabled. With Nagle's algorithm, the end of an output of several writes (a streamed response,
  // a
  // large file, several TLS records) waits for the client to acknowledge its previous partial segment, up to 40 ms with
  // delayed acknowledgments.
  Auto,

  // Always disable TCP_NODELAY (enable Nagle): fewer packets for streams of small writes, which may each wait 40 ms.
  Disabled,

  // Always enable TCP_NODELAY (disable Nagle).
  Enabled,
};

}
