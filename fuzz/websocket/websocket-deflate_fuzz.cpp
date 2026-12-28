#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "aeronet/raw-bytes.hpp"
#include "aeronet/websocket-compress.hpp"
#include "aeronet/websocket-deflate-context.hpp"
#include "aeronet/websocket-deflate.hpp"
#include "aeronet/zlib-gateway.hpp"
#include "aeronet/zlib-stream-raii.hpp"
#include "aeronet/zlib-variant.hpp"
#include "websocket-fuzz-content.hpp"
#include "websocket-fuzz-reference.hpp"

namespace aeronet {

struct WebSocketCompressTestAccess {
  static const char* Decompress(WebSocketDecompressor& decompressor, std::span<const std::byte> input, RawBytes& output,
                                std::size_t maxDecompressedSize, bool resetContext, std::size_t maxSliceSize) {
    return decompressor.decompress(input, output, maxDecompressedSize, resetContext, maxSliceSize);
  }
};

namespace websocket::fuzz {
namespace {

using namespace std::string_view_literals;

// A peer keeping no more than its window: the messages are inflated with zlib one output byte at a time, which then
// only finds the repeated strings that are in the window.
class StrictInflater {
 public:
  explicit StrictInflater(uint8_t windowBits) { _zs.initDecompress(ZlibVariant::raw, windowBits); }

  [[clang::no_sanitize("coverage")]] std::string inflate(std::span<const std::byte> compressed, bool resetContext) {
    if (resetContext) {
      ZInflateReset(_zs.stream);
    }
    std::string input(AsStr(compressed));
    input.append("\x00\x00\xff\xff"sv);
    ZSetInput(_zs.stream, input.data(), static_cast<uint32_t>(input.size()));
    std::string output;
    for (;;) {
      char ch;
      ZSetOutput(_zs.stream, &ch, 1);
      const auto ret = ZInflate(_zs.stream, Z_NO_FLUSH);
      if (_zs.stream.avail_out == 0) {
        output.push_back(ch);
        EXPECT_EQ(ret, Z_OK);
        continue;
      }
      EXPECT_TRUE(ret == Z_OK || ret == Z_BUF_ERROR) << "not valid within the window: " << ret;
      EXPECT_EQ(_zs.stream.avail_in, 0U);
      return output;
    }
  }

 private:
  ZStreamRAII _zs;
};

struct DeflateSetup {
  uint8_t serverMaxWindowBits;
  uint8_t clientMaxWindowBits;
  bool serverNoContextTakeover;
  bool clientNoContextTakeover;
  int8_t compressionLevel;
  bool fromServer;     // the direction of the messages
  bool sharedStreams;  // both ends use the streams shared by the connections of their event loop
};

struct Message {
  bool secondConnection;
  std::vector<Chunk> chunks;
};

// The messages of two connections, compressed by one end, are decompressed unchanged by the other one, and by any peer
// that only keeps the negotiated window, whatever the parameters negotiated.
void MessagesRoundTripWithinTheWindow(const std::vector<Message>& messages, const DeflateSetup& setup) {
  DeflateNegotiatedParams params;
  params.serverMaxWindowBits = setup.serverMaxWindowBits;
  params.clientMaxWindowBits = setup.clientMaxWindowBits;
  params.serverNoContextTakeover = setup.serverNoContextTakeover;
  params.clientNoContextTakeover = setup.clientNoContextTakeover;
  DeflateConfig config;
  config.compressionLevel = setup.compressionLevel;
  config.minCompressSize = 16;
  config.validate();
  const uint8_t windowBits = setup.fromServer ? setup.serverMaxWindowBits : setup.clientMaxWindowBits;
  const bool noContextTakeover = setup.fromServer ? setup.serverNoContextTakeover : setup.clientNoContextTakeover;

  struct Connection {
    Connection(const DeflateNegotiatedParams& negotiated, const DeflateConfig& deflateConfig, bool fromServer,
               uint8_t senderWindowBits, SharedDeflateStreams* pSenderStreams, SharedDeflateStreams* pReceiverStreams)
        : sender(negotiated, deflateConfig, fromServer, pSenderStreams),
          receiver(negotiated, deflateConfig, !fromServer, pReceiverStreams),
          strictReceiver(senderWindowBits) {}

    DeflateContext sender;
    DeflateContext receiver;
    StrictInflater strictReceiver;
    RawBytes compressed;  // kept from message to message, as the handler does
  };
  SharedDeflateStreams senderStreams;
  SharedDeflateStreams receiverStreams;
  SharedDeflateStreams* pSenderStreams = setup.sharedStreams ? &senderStreams : nullptr;
  SharedDeflateStreams* pReceiverStreams = setup.sharedStreams ? &receiverStreams : nullptr;
  std::array<Connection, 2> connections{
      Connection(params, config, setup.fromServer, windowBits, pSenderStreams, pReceiverStreams),
      Connection(params, config, setup.fromServer, windowBits, pSenderStreams, pReceiverStreams),
  };
  ContentGenerator generator;
  for (const Message& message : messages) {
    Connection& connection = connections[message.secondConnection ? 1U : 0U];
    const std::string content = generator.make(message.chunks, false);
    if (connection.sender.shouldSkipCompression(content.size())) {
      continue;
    }
    connection.compressed.clear();
    ASSERT_EQ(connection.sender.compress(AsBytes(content), connection.compressed), nullptr);
    ASSERT_FALSE(connection.compressed.empty());
    EXPECT_LE(connection.compressed.size(), content.size() + (content.size() / 8U) + 16U);
    EXPECT_EQ(connection.strictReceiver.inflate(connection.compressed, noContextTakeover), content);

    const ExactBuffer received(AsStr(connection.compressed));
    RawBytes decompressed;
    ASSERT_EQ(connection.receiver.decompress(received.bytes(), decompressed, content.size()), nullptr);
    EXPECT_EQ(AsStr(decompressed), content);
  }
}

std::vector<std::tuple<std::vector<Message>, DeflateSetup>> RoundTripSeeds() {
  // Messages referring to the previous one at any distance, incompressible ones between them.
  const std::vector<Message> messages{
      {false, {{"a first message, repeated below", 0, 300}, {"", 250, 600}}},
      {true, {{"", 0, 5000}}},
      {false, {{"", 506, 600}, {"x", 256, 17000}}},
      {false, {{"", 0, 34000}, {"", 32768, 600}}},
      {true, {{"", 32506, 4096}}},
  };
  std::vector<std::tuple<std::vector<Message>, DeflateSetup>> seeds;
  for (const uint8_t windowBits : {uint8_t{8}, uint8_t{9}, uint8_t{15}}) {
    for (const int8_t level : {int8_t{0}, int8_t{1}, int8_t{6}, int8_t{9}}) {
      const bool odd = (level % 2) != 0;
      seeds.emplace_back(messages, DeflateSetup{windowBits, windowBits, odd, !odd, level, true, odd});
      seeds.emplace_back(messages, DeflateSetup{windowBits, windowBits, odd, !odd, level, false, !odd});
    }
  }
  return seeds;
}

FUZZ_TEST(WebSocketDeflateFuzz, MessagesRoundTripWithinTheWindow)
    .WithDomains(
        fuzztest::VectorOf(fuzztest::StructOf<Message>(fuzztest::Arbitrary<bool>(), ChunksDomain())).WithMaxSize(8),
        fuzztest::StructOf<DeflateSetup>(fuzztest::InRange<uint8_t>(8, 15), fuzztest::InRange<uint8_t>(8, 15),
                                         fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                                         fuzztest::InRange<int8_t>(0, 9), fuzztest::Arbitrary<bool>(),
                                         fuzztest::Arbitrary<bool>()))
    .WithSeeds(RoundTripSeeds);

// Any data received as the successive compressed messages of a connection gives the same verdict and content whatever
// the slices that it is inflated in and the free space of the output, never more than a byte beyond the limit. The
// window is the largest one: below, zlib refuses a string repeated from beyond the window only when it is not in the
// current output anymore.
void AnyDataIsInflatedTheSameWay(const std::vector<std::string>& messages, uint32_t maxDecompressedSize,
                                 bool resetContext, uint32_t sliceSize, uint32_t outputCapacity) {
  WebSocketDecompressor wholeDecompressor;
  WebSocketDecompressor slicesDecompressor;
  for (const std::string& message : messages) {
    const ExactBuffer input(message);
    RawBytes whole;
    const char* wholeError = wholeDecompressor.decompress(input.bytes(), whole, maxDecompressedSize, resetContext);
    RawBytes slices(outputCapacity);
    const char* slicesError = WebSocketCompressTestAccess::Decompress(slicesDecompressor, input.bytes(), slices,
                                                                      maxDecompressedSize, resetContext, sliceSize);
    ASSERT_EQ(wholeError == nullptr, slicesError == nullptr)
        << (wholeError == nullptr ? "" : wholeError) << " / " << (slicesError == nullptr ? "" : slicesError);
    ASSERT_LE(whole.size(), std::size_t{maxDecompressedSize} + 1U);
    ASSERT_LE(slices.size(), std::size_t{maxDecompressedSize} + 1U);
    ASSERT_LE(whole.capacity(), std::size_t{maxDecompressedSize} + 1U) << "more memory than the limit";
    if (wholeError != nullptr) {
      return;  // the connection fails, with either verdict when the data is both too big and invalid
    }
    EXPECT_LE(whole.size(), maxDecompressedSize);
    EXPECT_EQ(AsStr(whole), AsStr(slices));
  }
}

// The messages of a connection compressed by the library, and raw DEFLATE data by hand: stored, final, empty and
// invalid blocks.
std::vector<std::tuple<std::vector<std::string>, uint32_t, bool, uint32_t, uint32_t>> InflateSeeds() {
  std::vector<std::string> compressedMessages;
  WebSocketCompressor compressor(6);
  ContentGenerator generator;
  for (const std::vector<Chunk>& chunks :
       {std::vector<Chunk>{{"Hello", 5, 100}}, std::vector<Chunk>{{"Hello", 60, 40}, {"", 0, 40}},
        std::vector<Chunk>{{"", 1, 40000}}}) {
    RawBytes compressed;
    EXPECT_EQ(compressor.compress(AsBytes(generator.make(chunks, true)), compressed, false), nullptr);
    compressedMessages.emplace_back(AsStr(compressed));
  }
  const std::vector<std::string> handMade{
      std::string("\xf2\x48\xcd\xc9\xc9\x07\x00"sv),                          // RFC 7692 §7.2.3.1
      std::string("\xf2\x00\x11\x00\x00"sv),                                  // §7.2.3.2, sharing the window
      std::string("\x00\x05\x00\xfa\xff\x48\x65\x6c\x6c\x6f\x00"sv),          // §7.2.3.3, a stored block
      std::string("\xf3\x48\xcd\xc9\xc9\x07\x00\x00"sv),                      // §7.2.3.4, a final block
      std::string("\xf2\x48\x05\x00\x00\x00\xff\xff\xca\xc9\xc9\x07\x00"sv),  // §7.2.3.5, two blocks
      std::string("\x00"sv),                                                  // §7.2.3.6, empty
      std::string(),
      std::string("\x03\x00"sv),
      std::string("\xf2\x00\x11\x00\x00"sv),
  };
  return {
      {compressedMessages, 100000, false, 1, 0},
      {compressedMessages, 30000, false, 7, 100},
      {handMade, 1000, false, 1, 0},
      {{handMade[0], handMade[2], handMade[3]}, 5, true, 3, 5},
      {{std::string("\x07"sv)}, 1000, false, 1, 0},
      {{std::string("\x00\x05\x00\xfa\xff\x48"sv)}, 1000, false, 2, 0},
      {{std::string("\x63\x00\x00"sv)}, 1, true, 1, 0},
  };
}

FUZZ_TEST(WebSocketDeflateFuzz, AnyDataIsInflatedTheSameWay)
    .WithDomains(fuzztest::VectorOf(fuzztest::String()).WithMaxSize(16),
                 fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 1000), fuzztest::InRange<uint32_t>(0, 200000)),
                 fuzztest::Arbitrary<bool>(), fuzztest::InRange<uint32_t>(1, 64), fuzztest::InRange<uint32_t>(0, 20000))
    .WithSeeds(InflateSeeds);

}  // namespace
}  // namespace websocket::fuzz
}  // namespace aeronet
