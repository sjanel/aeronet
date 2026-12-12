#pragma once

#include <fuzztest/fuzztest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "websocket-fuzz-reference.hpp"

// The messages of the WebSocket fuzz tests: small inputs describing payloads large enough for the compression windows
// and the thresholds of the library.
namespace aeronet::websocket::fuzz {

// A part of a message: 'literal', then 'length' bytes repeated from 'distance' bytes before them (in the previous
// messages too), as a DEFLATE stream refers to them, or incompressible bytes if 'distance' is 0.
struct Chunk {
  std::string literal;
  uint16_t distance;
  uint16_t length;
};

// Makes the successive messages of a fuzz test.
class ContentGenerator {
 public:
  // The message made of 'chunks', valid UTF-8 if 'text'. Not instrumented: a loop on each byte, of no interest to the
  // coverage.
  [[clang::no_sanitize("coverage")]] std::string make(const std::vector<Chunk>& chunks, bool text) {
    const std::size_t start = _history.size();
    for (const Chunk& chunk : chunks) {
      _history.append(chunk.literal);
      std::size_t pos = _history.size();
      const bool repeats = chunk.distance != 0 && chunk.distance <= pos;
      _history.resize(pos + chunk.length);
      for (char* pData = _history.data(); pos < _history.size(); ++pos) {
        if (repeats) {
          pData[pos] = pData[pos - chunk.distance];
        } else {
          // The same sequence in every run (xorshift32)
          _random ^= _random << 13U;
          _random ^= _random >> 17U;
          _random ^= _random << 5U;
          pData[pos] = static_cast<char>(_random >> 24U);
        }
      }
    }
    std::string message = _history.substr(start);
    if (text && !ReferenceIsUtf8(message)) {
      for (std::size_t pos = start; char& ch : message) {
        ch = static_cast<char>(ch & 0x7F);
        _history[pos++] = ch;
      }
    }
    return message;
  }

 private:
  std::string _history;
  uint32_t _random{2463534242U};
};

// Small chunks mostly, the others around the sizes of the windows (256 bytes to 32 KiB) and of the thresholds of the
// library (frame lengths, compression, payloads sent from where they are).
inline auto ChunkDomain() {
  return fuzztest::StructOf<Chunk>(
      fuzztest::OneOf(fuzztest::String().WithMaxSize(32), fuzztest::Utf8String()),
      fuzztest::OneOf(fuzztest::InRange<uint16_t>(0, 600), fuzztest::Arbitrary<uint16_t>(),
                      fuzztest::ElementOf<uint16_t>({0, 250, 251, 256, 257, 506, 512, 32506, 32768})),
      fuzztest::OneOf(fuzztest::InRange<uint16_t>(0, 600),
                      fuzztest::ElementOf<uint16_t>({125, 126, 4095, 4096, 5000, 17000, 34000})));
}

inline auto ChunksDomain() { return fuzztest::VectorOf(ChunkDomain()).WithMaxSize(4); }

}  // namespace aeronet::websocket::fuzz
