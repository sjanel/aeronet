#pragma once

#include <cstddef>

namespace aeronet {

// The start of the output of a protocol handler, to write with MSG_ZEROCOPY (see
// IProtocolHandler::getZerocopyOutput()).
struct ZerocopyOutput {
  std::size_t size{0};          // bytes to write, 0 if the output has no large payload
  std::size_t retainedSize{0};  // bytes that the memory holding their payloads counts for
  // Number of these payloads. 0 if the bytes are only what precedes a large payload, to write without MSG_ZEROCOPY.
  std::size_t nbPayloads{0};
};

}  // namespace aeronet
