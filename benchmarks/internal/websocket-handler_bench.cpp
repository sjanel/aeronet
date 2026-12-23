// Microbenchmark of WebSocketHandler::processInput() on the server side: masked frames of a client, received together,
// are parsed, unmasked, validated and delivered to onMessage.
//
//  - BM_TextMessage / BM_BinaryMessage: single frame messages, unmasked in place. The sizes cover the 3 encodings of
//    the payload length (7, 16 and 64 bits).
//  - BM_FragmentedTextMessage: text messages of 4 fragments, reassembled in the message buffer.
//  - BM_CompressedTextMessage: permessage-deflate messages of a single frame, without context takeover.
//
// The items are the messages.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "aeronet/raw-bytes.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-handler.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/websocket-compress.hpp"
#include "aeronet/websocket-deflate.hpp"
#endif

namespace {

using namespace aeronet::websocket;
using aeronet::RawBytes;

constexpr std::size_t kNbMessages = 16;

// Made of ASCII bytes: ASCII text stays valid UTF-8 whether it is masked or not, so that the frames unmasked in place
// by an iteration are valid input for the next one.
constexpr MaskingKey kMaskingKey = 0x12345678U;

std::string MakeText(std::size_t size) {
  std::string text(size, '\0');
  for (std::size_t pos = 0; pos < size; ++pos) {
    text[pos] = static_cast<char>('a' + (((pos * 7U) + (pos / 31U)) % 26U));
  }
  return text;
}

void ProcessMessages(benchmark::State& state, RawBytes& input, WebSocketHandler& handler) {
  for ([[maybe_unused]] auto iter : state) {
    const auto result = handler.processInput(input);
    if (result.bytesConsumed != input.size()) {
      state.SkipWithError("input not consumed");
      break;
    }
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kNbMessages));
}

WebSocketCallbacks MakeCallbacks() {
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [](std::span<const std::byte> payload, bool isBinary) {
    benchmark::DoNotOptimize(payload.data());
    benchmark::DoNotOptimize(isBinary);
  };
  return callbacks;
}

// Processes messages of state.range(0) bytes, each in 'nbFragments' frames.
void RunUncompressed(benchmark::State& state, Opcode opcode, std::size_t nbFragments) {
  const std::string text = MakeText(static_cast<std::size_t>(state.range(0)));
  const auto payload = std::as_bytes(std::span(text));
  const std::size_t fragmentSize = (payload.size() + nbFragments - 1U) / nbFragments;
  RawBytes input;
  for (std::size_t messagePos = 0; messagePos < kNbMessages; ++messagePos) {
    for (std::size_t pos = 0; pos < payload.size(); pos += fragmentSize) {
      const auto fragment = payload.subspan(pos, std::min(fragmentSize, payload.size() - pos));
      BuildFrame(input, pos == 0 ? opcode : Opcode::Continuation, fragment, pos + fragment.size() == payload.size(),
                 true, kMaskingKey);
    }
  }
  WebSocketHandler handler(WebSocketConfig{}, MakeCallbacks());
  ProcessMessages(state, input, handler);
}

void BM_TextMessage(benchmark::State& state) { RunUncompressed(state, Opcode::Text, 1); }
void BM_BinaryMessage(benchmark::State& state) { RunUncompressed(state, Opcode::Binary, 1); }
void BM_FragmentedTextMessage(benchmark::State& state) { RunUncompressed(state, Opcode::Text, 4); }

BENCHMARK(BM_TextMessage)->Arg(16)->Arg(125)->Arg(126)->Arg(1024)->Arg(65536);
BENCHMARK(BM_BinaryMessage)->Arg(16)->Arg(125)->Arg(126)->Arg(1024)->Arg(65536);
BENCHMARK(BM_FragmentedTextMessage)->Arg(64)->Arg(1024)->Arg(65536);

#ifdef AERONET_ENABLE_ZLIB
void BM_CompressedTextMessage(benchmark::State& state) {
  const std::string text = MakeText(static_cast<std::size_t>(state.range(0)));
  aeronet::WebSocketCompressor compressor(6);
  RawBytes compressed;
  if (compressor.compress(std::as_bytes(std::span(text)), compressed, false) != nullptr) {
    state.SkipWithError("compression failed");
    return;
  }
  RawBytes input;
  for (std::size_t messagePos = 0; messagePos < kNbMessages; ++messagePos) {
    BuildFrame(input, Opcode::Text, compressed, true, true, kMaskingKey, true);
  }
  // Without context takeover, the same compressed bytes are a valid message every time.
  DeflateNegotiatedParams params;
  params.serverMaxWindowBits = params.clientMaxWindowBits;
  params.clientNoContextTakeover = true;
  WebSocketHandler handler(WebSocketConfig{}, MakeCallbacks(), params);
  ProcessMessages(state, input, handler);
}

BENCHMARK(BM_CompressedTextMessage)->Arg(64)->Arg(1024)->Arg(65536);
#endif

}  // namespace

BENCHMARK_MAIN();
