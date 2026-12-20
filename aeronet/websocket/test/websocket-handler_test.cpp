#include "aeronet/websocket-handler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/websocket-deflate-context.hpp"
#include "aeronet/websocket-deflate.hpp"
#endif

namespace aeronet::websocket {
namespace {

constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();

std::span<const std::byte> sv_bytes(std::string_view sv) noexcept {
  return std::as_bytes(std::span<const char>(sv.data(), sv.size()));
}

std::span<const std::byte> buf_bytes(const RawBytes& buf) noexcept { return {buf.data(), buf.size()}; }

template <typename Container>
std::span<const std::byte> container_bytes(const Container& cont) noexcept {
  return std::as_bytes(std::span(cont));
}

// The header of a final frame of 'payloadSize' bytes, without its payload. Masked as a client sends it if 'masked'.
RawBytes HeaderOfFrame(Opcode opcode, std::size_t payloadSize, bool masked = false, bool rsv1 = false) {
  RawBytes header;
  BuildFrameHeader(header, opcode, payloadSize, masked, MaskingKey{0x12345678U}, rsv1);
  return header;
}

class WebSocketHandlerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Default to server-side configuration (clients must mask)
    WebSocketConfig config;
    config.isServerSide = false;  // Accept unmasked frames for easier testing
    handler = makeRecordingHandler(config);
  }

  // Callbacks recording what happened in this fixture.
  WebSocketCallbacks recordingCallbacks() {
    WebSocketCallbacks callbacks;
    callbacks.onMessage = [this](std::span<const std::byte> payload, bool isBinary) {
      lastMessageBinary = isBinary;
      lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
      messageCount++;
    };
    callbacks.onPing = [this](std::span<const std::byte> payload) {
      lastPingPayload = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
      pingCount++;
    };
    callbacks.onPong = [this](std::span<const std::byte> payload) {
      lastPongPayload = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
      pongCount++;
    };
    callbacks.onClose = [this](CloseCode code, std::string_view reason) {
      lastCloseCode = code;
      lastCloseReason = std::string(reason);
      closeCount++;
    };
    callbacks.onError = [this](CloseCode code, std::string_view message) {
      lastErrorCode = code;
      lastErrorMessage = std::string(message);
      errorCount++;
    };
    return callbacks;
  }

  // A handler with 'config' whose events are recorded in this fixture.
  std::unique_ptr<WebSocketHandler> makeRecordingHandler(WebSocketConfig config) {
    return std::make_unique<WebSocketHandler>(std::move(config), recordingCallbacks());
  }

#ifdef AERONET_ENABLE_ZLIB
  // A handler with 'config' and permessage-deflate negotiated with 'deflateParams', recorded in this fixture.
  std::unique_ptr<WebSocketHandler> makeRecordingHandler(WebSocketConfig config,
                                                         DeflateNegotiatedParams deflateParams) {
    return std::make_unique<WebSocketHandler>(std::move(config), recordingCallbacks(), deflateParams);
  }
#endif

  // Helper to build a masked frame (simulating client->server)
  static RawBytes BuildMaskedFrame(Opcode opcode, std::string_view payload, bool fin = true) {
    RawBytes frame;
    MaskingKey mask = MakeMask(0x12, 0x34, 0x56, 0x78);
    BuildFrame(frame, opcode, sv_bytes(payload), fin, true, mask);
    return frame;
  }

  // Helper to construct a MaskingKey from four bytes (matching previous
  // {std::byte, std::byte, std::byte, std::byte} ordering).
  static MaskingKey MakeMask(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) noexcept {
    return static_cast<MaskingKey>(b0) | (static_cast<MaskingKey>(b1) << 8U) | (static_cast<MaskingKey>(b2) << 16U) |
           (static_cast<MaskingKey>(b3) << 24U);
  }

  // Helper to build an unmasked frame (simulating server->client)
  static RawBytes BuildUnmaskedFrame(Opcode opcode, std::string_view payload, bool fin = true) {
    RawBytes frame;
    BuildFrame(frame, opcode, sv_bytes(payload), fin, false);
    return frame;
  }

  // Helper to process frame data
  // Feeds data like the server does: bytes not consumed by a call (incomplete trailing frame) stay in the input
  // buffer and are passed again, followed by the new data, at the next call.
  ProtocolProcessResult process(const RawBytes& data) {
    pendingInput.append(data.data(), data.size());
    const auto result = handler->processInput(buf_bytes(pendingInput));
    pendingInput.erase_front(result.bytesConsumed);
    return result;
  }

  // Expects the processing of 'input' to have failed the connection with 'code' and 'message', the whole input dropped.
  void expectFailure(const ProtocolProcessResult& result, const RawBytes& input, CloseCode code,
                     std::string_view message) const {
    EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
    EXPECT_EQ(result.bytesConsumed, input.size());
    EXPECT_EQ(errorCount, 1);
    EXPECT_EQ(lastErrorCode, code);
    EXPECT_EQ(lastErrorMessage, message);
    EXPECT_TRUE(handler->hasPendingOutput());  // the Close frame
  }

  // Expects the processing of the start of a frame to wait for the rest of it.
  static void expectIncompleteFrame(const ProtocolProcessResult& result) {
    EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
    EXPECT_EQ(result.bytesConsumed, 0U);
  }

  std::unique_ptr<WebSocketHandler> handler;
  RawBytes pendingInput;  // bytes of an incomplete frame, passed again with the next data (see process())

  // Tracking variables for callbacks
  std::string lastMessage;
  bool lastMessageBinary{false};
  int messageCount{0};

  std::string lastPingPayload;
  int pingCount{0};

  std::string lastPongPayload;
  int pongCount{0};

  CloseCode lastCloseCode{CloseCode::Normal};
  std::string lastCloseReason;
  int closeCount{0};

  CloseCode lastErrorCode{CloseCode::Normal};
  std::string lastErrorMessage;
  int errorCount{0};
};

}  // namespace

// ============================================================================
// Basic message tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ReceiveTextMessage) {
  auto frame = BuildUnmaskedFrame(Opcode::Text, "Hello, World!");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello, World!");
  EXPECT_FALSE(lastMessageBinary);
}

TEST_F(WebSocketHandlerTest, ReceiveBinaryMessage) {
  static constexpr uint8_t binaryData[]{0xDE, 0xAD, 0xBE, 0xEF};
  RawBytes frame;
  BuildFrame(frame, Opcode::Binary, container_bytes(binaryData), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_TRUE(lastMessageBinary);
  EXPECT_EQ(lastMessage.size(), 4);
}

TEST_F(WebSocketHandlerTest, ReceiveEmptyMessage) {
  auto frame = BuildUnmaskedFrame(Opcode::Text, "");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "");
}

TEST_F(WebSocketHandlerTest, ReceiveMultipleMessages) {
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, "First");
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "Second");

  // Concatenate frames
  RawBytes combined;
  combined.append(frame1.data(), frame1.size());
  combined.append(frame2.data(), frame2.size());

  (void)process(combined);

  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "Second");
}

// ============================================================================
// Fragmentation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ReceiveFragmentedMessage) {
  // First fragment: opcode=Text, FIN=0
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Hello, ", false);
  // Continuation: opcode=Continuation, FIN=0
  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, "World", false);
  // Final fragment: opcode=Continuation, FIN=1
  auto frag3 = BuildUnmaskedFrame(Opcode::Continuation, "!", true);

  process(frag1);
  EXPECT_EQ(messageCount, 0);  // Not complete yet

  process(frag2);
  EXPECT_EQ(messageCount, 0);  // Still not complete

  (void)process(frag3);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello, World!");
}

TEST_F(WebSocketHandlerTest, UnexpectedContinuationFrame) {
  // Continuation frame without a preceding data frame
  auto frame = BuildUnmaskedFrame(Opcode::Continuation, "data", true);
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

TEST_F(WebSocketHandlerTest, NewMessageDuringFragment) {
  // Start a fragmented message
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Start", false);
  process(frag1);

  // Try to start a new message before completing
  auto newMsg = BuildUnmaskedFrame(Opcode::Binary, "New", true);
  auto result = process(newMsg);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// Control frame tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ReceivePing) {
  RawBytes frame;
  BuildCloseFrame(frame, CloseCode::Normal, "");  // Just to get structure
  frame.clear();
  BuildFrame(frame, Opcode::Ping, sv_bytes(std::string_view("ping data", 9)), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingCount, 1);
  EXPECT_EQ(lastPingPayload, "ping data");

  // Handler should have queued a Pong response
  EXPECT_TRUE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, ReceivePong) {
  RawBytes frame;
  BuildFrame(frame, Opcode::Pong, sv_bytes(std::string_view("pong data", 9)), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(pongCount, 1);
  EXPECT_EQ(lastPongPayload, "pong data");
}

TEST_F(WebSocketHandlerTest, ReceiveClose) {
  RawBytes frame;
  BuildCloseFrame(frame, CloseCode::Normal, "Goodbye");

  (void)process(frame);

  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(lastCloseCode, CloseCode::Normal);
  EXPECT_EQ(lastCloseReason, "Goodbye");

  // Handler should have queued a Close response
  EXPECT_TRUE(handler->hasPendingOutput());
  EXPECT_TRUE(handler->isClosing());
}

TEST_F(WebSocketHandlerTest, ControlFrameDuringFragment) {
  // Control frames can be interleaved during fragmented messages
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Part1", false);
  process(frag1);

  // Receive a ping during fragmentation
  RawBytes pingFrame;
  BuildFrame(pingFrame, Opcode::Ping, sv_bytes("ping"), true, false);
  auto pingResult = process(pingFrame);

  EXPECT_EQ(pingResult.action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingCount, 1);

  // Continue with fragment
  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, "Part2", true);
  process(frag2);

  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Part1Part2");
}

// ============================================================================
// UTF-8 validation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ValidUtf8Text) {
  // Valid UTF-8 with multi-byte characters
  auto frame = BuildUnmaskedFrame(Opcode::Text, "Hello 世界 🌍");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello 世界 🌍");
}

TEST_F(WebSocketHandlerTest, InvalidUtf8Text) {
  // Invalid UTF-8 sequence
  static constexpr char invalidUtf8[]{'\xC0', '\x80', 'a', 'b'};  // Overlong encoding
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(invalidUtf8), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8SurrogatePairInvalid) {
  // UTF-16 surrogate pair encoded in UTF-8 (invalid)
  static constexpr char surrogate[]{'\xED', '\xA0', '\x80'};  // U+D800 surrogate
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(surrogate), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// ============================================================================
// Send API tests
// ============================================================================

TEST_F(WebSocketHandlerTest, SendText) {
  EXPECT_TRUE(handler->sendText("Hello"));
  EXPECT_TRUE(handler->hasPendingOutput());

  auto output = handler->getPendingOutput();
  EXPECT_FALSE(output.empty());
}

TEST_F(WebSocketHandlerTest, SendBinary) {
  static constexpr std::byte data[]{std::byte{1}, std::byte{2}, std::byte{3}};
  EXPECT_TRUE(handler->sendBinary(data));
  EXPECT_TRUE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, SendPing) {
  static constexpr std::byte payload[]{std::byte{'p'}, std::byte{'i'}, std::byte{'n'}, std::byte{'g'}};
  EXPECT_TRUE(handler->sendPing(payload));
  EXPECT_TRUE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, SendClose) {
  EXPECT_TRUE(handler->sendClose(CloseCode::Normal, "Goodbye"));
  EXPECT_TRUE(handler->isClosing());
  EXPECT_TRUE(handler->hasPendingOutput());

  // Second close should fail
  EXPECT_FALSE(handler->sendClose(CloseCode::Normal, "Again"));
}

TEST_F(WebSocketHandlerTest, SendAfterClose) {
  handler->sendClose(CloseCode::Normal, "Bye");

  // Sending messages after close should fail
  EXPECT_FALSE(handler->sendText("Hello"));
  EXPECT_FALSE(handler->sendBinary({}));
  EXPECT_FALSE(handler->sendPing({}));
}

// ============================================================================
// Output management tests
// ============================================================================

TEST_F(WebSocketHandlerTest, OutputWrittenPartially) {
  handler->sendText("Test message");

  auto output = handler->getPendingOutput();
  std::size_t totalSize = output.size();

  // Simulate partial write
  handler->onOutputWritten(5);

  // Should still have pending output
  EXPECT_TRUE(handler->hasPendingOutput());
  auto remaining = handler->getPendingOutput();
  EXPECT_EQ(remaining.size(), totalSize - 5);
}

TEST_F(WebSocketHandlerTest, OutputWrittenFully) {
  handler->sendText("Test");

  auto output = handler->getPendingOutput();
  handler->onOutputWritten(output.size());

  EXPECT_FALSE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, DrainOutputBufferReturnsFalseWhenEmpty) {
  HttpMessageData dest;

  EXPECT_FALSE(handler->drainOutputBuffer(dest));
  EXPECT_TRUE(dest.empty());
}

TEST_F(WebSocketHandlerTest, DrainOutputBufferMovesPendingOutputIntoEmptyDestination) {
  ASSERT_TRUE(handler->sendText("Test"));
  const auto output = handler->getPendingOutput();
  const auto* outputData = reinterpret_cast<const char*>(output.data());
  const std::string expected(outputData, output.size());
  HttpMessageData dest;

  EXPECT_TRUE(handler->drainOutputBuffer(dest));

  EXPECT_FALSE(handler->hasPendingOutput());
  EXPECT_EQ(dest.firstBuffer(), expected);
  EXPECT_EQ(dest.firstBuffer().data(), outputData);
}

TEST_F(WebSocketHandlerTest, DrainOutputBufferAppendsToNonEmptyDestination) {
  ASSERT_TRUE(handler->sendText("Test"));
  const auto output = handler->getPendingOutput();
  std::string expected("prefix");
  expected.append(reinterpret_cast<const char*>(output.data()), output.size());
  HttpMessageData dest(RawChars("prefix"));

  EXPECT_TRUE(handler->drainOutputBuffer(dest));

  EXPECT_FALSE(handler->hasPendingOutput());
  EXPECT_EQ(dest.firstBuffer(), expected);
}

TEST_F(WebSocketHandlerTest, DrainOutputBufferCopiesPartiallyWrittenOutput) {
  ASSERT_TRUE(handler->sendText("Test"));
  handler->onOutputWritten(1);
  const auto output = handler->getPendingOutput();
  const std::string expected(reinterpret_cast<const char*>(output.data()), output.size());
  HttpMessageData dest;

  EXPECT_TRUE(handler->drainOutputBuffer(dest));

  EXPECT_FALSE(handler->hasPendingOutput());
  EXPECT_EQ(dest.firstBuffer(), expected);
}

// ============================================================================
// Close handshake tests
// ============================================================================

TEST_F(WebSocketHandlerTest, CloseHandshakeInitiatedByUs) {
  handler->sendClose(CloseCode::GoingAway, "Bye");
  EXPECT_TRUE(handler->isClosing());
  EXPECT_FALSE(handler->isCloseComplete());

  // Receive close response
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::GoingAway, "Bye");
  auto result = process(closeFrame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_TRUE(handler->isCloseComplete());
}

TEST_F(WebSocketHandlerTest, CloseHandshakeInitiatedByPeer) {
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::Normal, "Peer closing");
  (void)process(closeFrame);

  EXPECT_TRUE(handler->isClosing());
  EXPECT_TRUE(handler->isCloseComplete());
  EXPECT_TRUE(handler->hasPendingOutput());  // Should echo Close
}

// A server closes the TCP connection right after answering a client initiated close (RFC 6455 section 7.1.1), so
// that it holds the TIME_WAIT state and not the client.
TEST_F(WebSocketHandlerTest, ServerClosesConnectionAfterAnsweringPeerClose) {
  WebSocketConfig config;
  config.isServerSide = true;
  auto serverHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::Normal, "bye", true, MaskingKey{0x12345678});
  const auto result = serverHandler->processInput(buf_bytes(closeFrame));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(result.bytesConsumed, closeFrame.size());
  EXPECT_TRUE(serverHandler->isCloseComplete());
  EXPECT_TRUE(serverHandler->hasPendingOutput());  // the Close response, written before the connection is closed
}

// ============================================================================
// Received Close frame validation (RFC 6455 §5.5.1, §7.4)
// ============================================================================

namespace {

class WebSocketReceivedCloseTest : public ::testing::Test {
 protected:
  WebSocketReceivedCloseTest() {
    WebSocketCallbacks callbacks;
    callbacks.onClose = [this](CloseCode code, std::string_view reason) {
      closeCode = code;
      closeReason = std::string(reason);
      ++closeCount;
    };
    callbacks.onError = [this](CloseCode code, std::string_view) {
      errorCode = code;
      ++errorCount;
    };
    WebSocketConfig config;
    config.isServerSide = true;
    handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));
  }

  // Process a Close frame of a client (masked) with a raw payload, which may be invalid.
  ProtocolProcessResult receiveClose(std::span<const std::byte> payload) {
    RawBytes frame;
    BuildFrame(frame, Opcode::Close, payload, true, true, MaskingKey{0x12345678});
    const auto result = handler->processInput(buf_bytes(frame));
    EXPECT_EQ(result.bytesConsumed, frame.size());
    return result;
  }

  ProtocolProcessResult receiveClose(uint16_t code, std::string_view reason) {
    RawBytes payload(reason.size() + 2U);
    std::byte* pData = payload.data();

    *pData++ = static_cast<std::byte>(code >> 8U);
    *pData++ = static_cast<std::byte>(code & 0xFFU);

    if (!reason.empty()) {
      std::memcpy(pData, reason.data(), reason.size());
      pData += reason.size();
    }

    payload.setEnd(pData);

    return receiveClose(payload);
  }

  // Code and reason of the Close frame sent by the handler, which must be its whole output.
  [[nodiscard]] ClosePayload sentClose() const {
    const auto output = handler->getPendingOutput();
    const auto frame = ParseFrame(output, kNoLimit, false);
    EXPECT_EQ(frame.status, FrameParseResult::Status::Complete);
    EXPECT_EQ(frame.header.opcode, Opcode::Close);
    EXPECT_EQ(frame.bytesConsumed, output.size());
    return ParseClosePayload(frame.payload);
  }

  void expectFailedWith(const ProtocolProcessResult& result, CloseCode expectedCode) const {
    EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
    EXPECT_EQ(errorCount, 1);
    EXPECT_EQ(errorCode, expectedCode);
    EXPECT_EQ(closeCount, 0);
    const auto sent = sentClose();
    EXPECT_EQ(sent.code, expectedCode);
    EXPECT_FALSE(sent.reason.empty());
  }

  std::unique_ptr<WebSocketHandler> handler;
  std::string closeReason;
  int closeCount{0};
  int errorCount{0};
  CloseCode closeCode{CloseCode::Normal};
  CloseCode errorCode{CloseCode::Normal};
};

class WebSocketInvalidCloseCodeTest : public WebSocketReceivedCloseTest,
                                      public ::testing::WithParamInterface<uint16_t> {};

class WebSocketValidCloseCodeTest : public WebSocketReceivedCloseTest,
                                    public ::testing::WithParamInterface<uint16_t> {};

}  // namespace

// Codes that may not be sent fail the connection with 1002 instead of being echoed. An explicit 1005 included.
TEST_P(WebSocketInvalidCloseCodeTest, FailsTheConnection) {
  expectFailedWith(receiveClose(GetParam(), "bye"), CloseCode::ProtocolError);
}

INSTANTIATE_TEST_SUITE_P(WebSocketReceivedClose, WebSocketInvalidCloseCodeTest,
                         ::testing::Values(0, 999, 1004, 1005, 1006, 1015, 1016, 1100, 2000, 2999, 5000, 65535));

TEST_P(WebSocketValidCloseCodeTest, IsEchoed) {
  const auto result = receiveClose(GetParam(), "bye");
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 0);
  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(static_cast<uint16_t>(closeCode), GetParam());
  EXPECT_EQ(closeReason, "bye");
  const auto sent = sentClose();
  EXPECT_EQ(static_cast<uint16_t>(sent.code), GetParam());
  EXPECT_EQ(sent.reason, "bye");
}

INSTANTIATE_TEST_SUITE_P(WebSocketReceivedClose, WebSocketValidCloseCodeTest,
                         ::testing::Values(1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011, 1012, 1013, 1014, 3000,
                                           3999, 4000, 4999));

TEST_F(WebSocketReceivedCloseTest, EmptyPayloadIsEchoedWithoutStatusCode) {
  const auto result = receiveClose(std::span<const std::byte>{});
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 0);
  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(closeCode, CloseCode::NoStatusReceived);
  const auto output = handler->getPendingOutput();
  const auto frame = ParseFrame(output, kNoLimit, false);
  ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_EQ(frame.header.opcode, Opcode::Close);
  EXPECT_TRUE(frame.payload.empty());
}

TEST_F(WebSocketReceivedCloseTest, OneBytePayloadFailsTheConnection) {
  const std::byte payload[]{std::byte{0x03}};
  expectFailedWith(receiveClose(payload), CloseCode::ProtocolError);
}

TEST_F(WebSocketReceivedCloseTest, ReasonNotUtf8FailsTheConnection) {
  expectFailedWith(receiveClose(1000, "bad \xC3\x28"), CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketReceivedCloseTest, Utf8ReasonIsEchoed) {
  static constexpr std::string_view kReason = "caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80";
  (void)receiveClose(1001, kReason);
  EXPECT_EQ(errorCount, 0);
  EXPECT_EQ(closeReason, kReason);
  EXPECT_EQ(sentClose().reason, kReason);
}

// The peer answers our Close with an invalid one: the connection fails without a second Close frame.
TEST_F(WebSocketReceivedCloseTest, InvalidCloseAnsweringOurs) {
  ASSERT_TRUE(handler->sendClose(CloseCode::GoingAway, "bye"));
  handler->onOutputWritten(handler->getPendingOutput().size());

  const auto result = receiveClose(1006, {});
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(errorCode, CloseCode::ProtocolError);
  EXPECT_EQ(closeCount, 0);
  EXPECT_FALSE(handler->hasPendingOutput());
}

// While the server drains, the sweep closes the connection with Going Away, once, then gives up after closeTimeout.
TEST_F(WebSocketReceivedCloseTest, DrainSendsGoingAwayThenTimesOut) {
  const auto now = std::chrono::steady_clock::now();
  EXPECT_TRUE(handler->onSweep(now, false));
  EXPECT_FALSE(handler->hasPendingOutput());

  EXPECT_TRUE(handler->onSweep(now, true));
  EXPECT_EQ(sentClose().code, CloseCode::GoingAway);
  handler->onOutputWritten(handler->getPendingOutput().size());
  EXPECT_TRUE(handler->onSweep(now, true));
  EXPECT_FALSE(handler->hasPendingOutput());  // a single Close frame

  EXPECT_FALSE(handler->onSweep(handler->closeInitiatedAt() + handler->config().closeTimeout, true));
}

// An application closing with a code reserved for APIs sends a Close frame without status code (RFC 6455 §7.4.1).
TEST_F(WebSocketReceivedCloseTest, SendCloseWithReservedCodeHasNoStatusCode) {
  ASSERT_TRUE(handler->sendClose(CloseCode::AbnormalClosure, "gone"));
  const auto output = handler->getPendingOutput();
  const auto frame = ParseFrame(output, kNoLimit, false);
  ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_EQ(frame.header.opcode, Opcode::Close);
  EXPECT_TRUE(frame.payload.empty());
}

// ============================================================================
// Message size limit tests
// ============================================================================

TEST_F(WebSocketHandlerTest, MessageTooLarge) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 100;  // Small limit
  handler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  // Try to send a large message via fragments
  std::string largePayload(60, 'X');
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, largePayload, false);
  process(frag1);

  // Second fragment exceeds limit
  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, largePayload, true);
  auto result = process(frag2);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, MessageTooLargeTriggersOnError) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 100;  // Small limit

  // Capture errors via callbacks
  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };

  auto limitedHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  // Send fragmented message that exceeds maxMessageSize
  std::string largePayload(60, 'X');
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, largePayload, false);
  (void)limitedHandler->processInput(buf_bytes(frag1));

  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, largePayload, true);
  auto result = limitedHandler->processInput(buf_bytes(frag2));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_EQ(lastErrorMessage, "Message too large");
}

// A frame larger than maxMessageSize fails as soon as its length is read, before its payload (below maxFrameSize) is
// received: a peer cannot make the receiver buffer more than a message.
TEST_F(WebSocketHandlerTest, MessageTooLargeFailsAtTheFrameHeader) {
  for (const bool isServerSide : {false, true}) {
    for (const Opcode opcode : {Opcode::Text, Opcode::Binary}) {
      for (const std::size_t payloadSize : {std::size_t{1001}, std::size_t{10} << 20U}) {
        SCOPED_TRACE(::testing::Message() << isServerSide << ' ' << static_cast<int>(opcode) << ' ' << payloadSize);
        WebSocketConfig config;
        config.isServerSide = isServerSide;
        config.maxMessageSize = 1000;
        handler = makeRecordingHandler(config);
        pendingInput.clear();
        errorCount = 0;
        RawBytes header = HeaderOfFrame(opcode, payloadSize, isServerSide);
        if (isServerSide) {
          header.setSize(header.size() - kMaskingKeySize);  // the length is known before the masking key
        }
        expectFailure(process(header), header, CloseCode::MessageTooBig, "Message too large");
      }
    }
  }
}

TEST_F(WebSocketHandlerTest, FrameOfMaxMessageSizeIsWaitedFor) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1000;
  handler = makeRecordingHandler(config);
  expectIncompleteFrame(process(HeaderOfFrame(Opcode::Binary, 1000)));
  RawBytes payload;
  payload.append(sv_bytes(std::string(1000, 'p')));
  EXPECT_EQ(process(payload).action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, std::string(1000, 'p'));
}

// A continuation frame may fill its message up to maxMessageSize: one announcing more fails at its header.
TEST_F(WebSocketHandlerTest, ContinuationBeyondTheRestOfItsMessageFailsAtItsHeader) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1000;
  const std::string first(600, 'a');
  const std::string rest(400, 'b');

  handler = makeRecordingHandler(config);
  (void)process(BuildUnmaskedFrame(Opcode::Binary, first, false));
  const RawBytes header = HeaderOfFrame(Opcode::Continuation, rest.size() + 1U);
  expectFailure(process(header), header, CloseCode::MessageTooBig, "Message too large");

  handler = makeRecordingHandler(config);
  pendingInput.clear();
  (void)process(BuildUnmaskedFrame(Opcode::Binary, first, false));
  expectIncompleteFrame(process(HeaderOfFrame(Opcode::Continuation, rest.size())));
  RawBytes payload;
  payload.append(sv_bytes(rest));
  EXPECT_EQ(process(payload).action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, first + rest);
}

// Control frames are not part of the message they interleave with: a Ping of 125 bytes is answered even when the
// message in progress leaves no room.
TEST_F(WebSocketHandlerTest, ControlFramesAreNotLimitedByTheMessageInProgress) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1;
  handler = makeRecordingHandler(config);
  const std::string pingPayload(kMaxControlFramePayload, 'p');
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Ping, pingPayload)).action,
            ProtocolProcessResult::Action::ResponseReady);
  (void)process(BuildUnmaskedFrame(Opcode::Binary, "x", false));
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Ping, pingPayload)).action,
            ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingCount, 2);
  EXPECT_EQ(lastPingPayload, pingPayload);
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Continuation, "", true)).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "x");
  EXPECT_EQ(errorCount, 0);
}

// A frame out of the sequence of the fragments of a message, also too large for a message, is a protocol error, as
// once received.
TEST_F(WebSocketHandlerTest, OutOfSequenceFrameTooLargeForItsMessageIsAProtocolError) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 10;

  handler = makeRecordingHandler(config);
  RawBytes header = HeaderOfFrame(Opcode::Continuation, 100);
  expectFailure(process(header), header, CloseCode::ProtocolError, "Unexpected continuation frame");

  handler = makeRecordingHandler(config);
  errorCount = 0;
  (void)process(BuildUnmaskedFrame(Opcode::Text, "abc", false));
  header = HeaderOfFrame(Opcode::Binary, 100);
  expectFailure(process(header), header, CloseCode::ProtocolError, "Expected continuation frame");
}

// Beyond maxFrameSize, a frame is too large whatever its message.
TEST_F(WebSocketHandlerTest, FrameBeyondMaxFrameSizeIsTooLargeWhateverItsMessage) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1000;
  config.maxFrameSize = 100;
  for (const Opcode opcode : {Opcode::Binary, Opcode::Continuation, Opcode::Ping}) {
    SCOPED_TRACE(static_cast<int>(opcode));
    handler = makeRecordingHandler(config);
    pendingInput.clear();
    errorCount = 0;
    const RawBytes header = HeaderOfFrame(opcode, 101);
    expectFailure(process(header), header, CloseCode::MessageTooBig, "Frame payload too large");
  }
}

// ============================================================================
// Incomplete frame handling tests
// ============================================================================

TEST_F(WebSocketHandlerTest, IncompleteFrame) {
  auto frame = BuildUnmaskedFrame(Opcode::Text, "Complete message");

  // Only send half the frame
  RawBytes partial;
  partial.append(frame.data(), frame.size() / 2);

  auto result = process(partial);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 0);

  // Send the rest
  RawBytes rest;
  rest.append(frame.data() + (frame.size() / 2), frame.size() - (frame.size() / 2));
  result = process(rest);

  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Complete message");
}

// ============================================================================
// Factory function tests
// ============================================================================

TEST_F(WebSocketHandlerTest, CreateServerHandler) {
  auto serverHandler = CreateServerWebSocketHandler();
  EXPECT_EQ(serverHandler->type(), ProtocolType::WebSocket);
  EXPECT_TRUE(serverHandler->config().isServerSide);
}

TEST_F(WebSocketHandlerTest, CreateClientHandler) {
  auto clientHandler = CreateClientWebSocketHandler();
  EXPECT_EQ(clientHandler->type(), ProtocolType::WebSocket);
  EXPECT_FALSE(clientHandler->config().isServerSide);
}

// ============================================================================
// Protocol type test
// ============================================================================

TEST_F(WebSocketHandlerTest, ProtocolType) { EXPECT_EQ(handler->type(), ProtocolType::WebSocket); }

// ============================================================================
// Lifecycle tests
// ============================================================================

TEST_F(WebSocketHandlerTest, OnTransportClosing) {
  handler->onTransportClosing();
  EXPECT_TRUE(handler->isCloseComplete());
}

// ============================================================================
// Move semantics tests
// ============================================================================

TEST_F(WebSocketHandlerTest, MoveConstruction) {
  handler->sendText("Hello");
  EXPECT_TRUE(handler->hasPendingOutput());

  WebSocketHandler movedHandler(std::move(*handler));

  EXPECT_EQ(movedHandler.type(), ProtocolType::WebSocket);
  EXPECT_TRUE(movedHandler.hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, MoveAssignment) {
  handler->sendText("Hello");
  EXPECT_TRUE(handler->hasPendingOutput());

  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketHandler newHandler(config, WebSocketCallbacks());
  newHandler = std::move(*handler);

  EXPECT_EQ(newHandler.type(), ProtocolType::WebSocket);
  EXPECT_TRUE(newHandler.hasPendingOutput());
}

// ============================================================================
// Client-side masking tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ClientSideMasksOutgoingFrames) {
  // Create a client-side handler
  WebSocketConfig config;
  config.isServerSide = false;  // Client side - should mask outgoing
  auto clientHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  clientHandler->sendText("Hello");
  EXPECT_TRUE(clientHandler->hasPendingOutput());

  auto output = clientHandler->getPendingOutput();
  ASSERT_GE(output.size(), 2);

  // Second byte should have mask bit set
  auto byte1 = static_cast<uint8_t>(output[1]);
  EXPECT_TRUE((byte1 & 0x80U) != 0);  // MASK bit should be set
}

// The masking keys come from the secure generator of the system, by batches of 64: more frames than a batch get
// distinct keys (the odds of a collision among 200 random 32-bit keys are below 1e-5), and are unmasked correctly.
TEST_F(WebSocketHandlerTest, ClientMaskingKeysAreRandom) {
  WebSocketConfig config;
  config.isServerSide = false;
  WebSocketHandler clientHandler(config, WebSocketCallbacks());

  static constexpr std::size_t kNbFrames = 200;
  vector<MaskingKey> keys;
  for (std::size_t idx = 0; idx < kNbFrames; ++idx) {
    const std::string text = "message " + std::to_string(idx);
    ASSERT_TRUE(clientHandler.sendText(text));
    const auto output = clientHandler.getPendingOutput();
    const auto frame = ParseFrame(output, kNoLimit, /*isServerSide=*/true);
    ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
    ASSERT_TRUE(frame.header.masked);
    vector<std::byte> payload(frame.payload.begin(), frame.payload.end());
    ApplyMask(payload, frame.header.maskingKey);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()), text);
    keys.push_back(frame.header.maskingKey);
    clientHandler.onOutputWritten(output.size());
  }
  std::ranges::sort(keys);
  EXPECT_EQ(std::ranges::unique(keys).begin(), keys.end());
}

TEST_F(WebSocketHandlerTest, ServerSideDoesNotMaskOutgoing) {
  // Create server-side handler
  WebSocketConfig config;
  config.isServerSide = true;
  auto serverHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  serverHandler->sendText("Hello");
  EXPECT_TRUE(serverHandler->hasPendingOutput());

  auto output = serverHandler->getPendingOutput();
  ASSERT_GE(output.size(), 2);

  // Second byte should NOT have mask bit set
  auto byte1 = static_cast<uint8_t>(output[1]);
  EXPECT_FALSE((byte1 & 0x80U) != 0);  // MASK bit should NOT be set
}

// ============================================================================
// Server-side masked frame processing tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ServerSideReceivesMaskedFrame) {
  // Create server-side handler
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };
  auto serverHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  // Build a masked frame (client->server)
  auto maskedFrame = BuildMaskedFrame(Opcode::Text, "Hello");

  auto result = serverHandler->processInput(buf_bytes(maskedFrame));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello");
}

// ============================================================================
// Pong during close tests
// ============================================================================

TEST_F(WebSocketHandlerTest, SendPongDuringCloseSent) {
  // Initiate close
  handler->sendClose(CloseCode::Normal, "Closing");
  EXPECT_TRUE(handler->isClosing());

  // Clear output
  auto output = handler->getPendingOutput();
  handler->onOutputWritten(output.size());

  // Should still be able to send pong during close handshake
  static constexpr std::byte payload[]{std::byte{'p'}, std::byte{'o'}, std::byte{'n'}, std::byte{'g'}};
  EXPECT_TRUE(handler->sendPong(payload));
  EXPECT_TRUE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, SendPongAfterClosed) {
  // Complete close
  handler->onTransportClosing();
  EXPECT_TRUE(handler->isCloseComplete());

  // Should NOT be able to send pong after closed
  static constexpr std::byte payload[]{std::byte{'p'}, std::byte{'o'}, std::byte{'n'}, std::byte{'g'}};
  EXPECT_FALSE(handler->sendPong(payload));
}

// ============================================================================
// RSV bits validation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, RSVBitsSetRejectsFrame) {
  // Build a frame with RSV1 bit set (would be for extensions)
  RawBytes frame;
  frame.push_back(std::byte{0x91});  // FIN=1, RSV1=1, opcode=Text
  frame.push_back(std::byte{0x05});  // MASK=0, length=5
  frame.append(reinterpret_cast<const std::byte*>("Hello"), 5);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// Reserved opcode validation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ReservedOpcodeRejectsFrame) {
  // Build a frame with reserved opcode (e.g., 3)
  RawBytes frame;
  frame.push_back(std::byte{0x83});  // FIN=1, opcode=3 (reserved)
  frame.push_back(std::byte{0x00});  // MASK=0, length=0

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// Control frame fragmentation validation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, FragmentedPingRejectsFrame) {
  // Build a Ping frame with FIN=0 (invalid - control frames can't be fragmented)
  RawBytes frame;
  frame.push_back(std::byte{0x09});  // FIN=0, opcode=Ping
  frame.push_back(std::byte{0x00});  // MASK=0, length=0

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// Control frame payload too large tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ControlFramePayloadTooLarge) {
  // Build a Ping frame with payload > 125 bytes
  RawBytes frame;
  frame.push_back(std::byte{0x89});  // FIN=1, opcode=Ping
  frame.push_back(std::byte{126});   // MASK=0, 16-bit length indicator
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{130});  // 130 bytes > 125
  // Add 130 bytes of payload
  for (int idx = 0; idx < 130; ++idx) {
    frame.push_back(std::byte{'X'});
  }

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// Pong payload truncation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, SendPongTruncatesLongPayload) {
  // Create a server-side handler (no masking = smaller output)
  WebSocketConfig config;
  config.isServerSide = true;
  auto serverHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  // Send pong with payload > 125 bytes
  std::byte longPayload[150];
  std::ranges::fill(longPayload, std::byte{'X'});

  EXPECT_TRUE(serverHandler->sendPong(longPayload));
  EXPECT_TRUE(serverHandler->hasPendingOutput());

  // Verify the output frame has truncated payload
  auto output = serverHandler->getPendingOutput();
  // Frame should be 2 (header) + 125 (truncated payload) = 127 bytes for unmasked
  EXPECT_EQ(output.size(), 127);
}

// ============================================================================
// Empty getPendingOutput tests
// ============================================================================

TEST_F(WebSocketHandlerTest, GetPendingOutputEmpty) {
  EXPECT_FALSE(handler->hasPendingOutput());
  auto output = handler->getPendingOutput();
  EXPECT_TRUE(output.empty());
}

// ============================================================================
// Unknown control opcode tests
// ============================================================================

TEST_F(WebSocketHandlerTest, UnknownControlOpcode) {
  // Build a frame with control opcode 0x0B (reserved control opcode)
  RawBytes frame;
  frame.push_back(std::byte{0x8B});  // FIN=1, opcode=0x0B
  frame.push_back(std::byte{0x00});  // MASK=0, length=0

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
}

// ============================================================================
// UTF-8 validation edge cases
// ============================================================================

TEST_F(WebSocketHandlerTest, Utf8IncompleteAtEnd) {
  // UTF-8 sequence starting but incomplete at end of data
  static constexpr char incomplete[]{'a', static_cast<char>(0xC2), 'b'};  // 0xC2 starts 2-byte seq
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(incomplete), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// ============================================================================
// Fragmented text messages: UTF-8 validated fragment by fragment (fail fast)
// ============================================================================

// Invalid UTF-8 fails the connection with the fragment holding it, without waiting for the end of the message (Autobahn
// case 6.4.1).
TEST_F(WebSocketHandlerTest, InvalidUtf8FailsWithItsFragment) {
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Text, "valid start", false)).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Continuation, "\xF4\x90\x80\x80", false)).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(messageCount, 0);
}

TEST_F(WebSocketHandlerTest, InvalidUtf8InFirstFragment) {
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Text, "\xC0\x80", false)).action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// A code point split between fragments fails with the first byte that cannot continue it (Autobahn case 6.4.2: F4 then
// 90, above U+10FFFF).
TEST_F(WebSocketHandlerTest, InvalidUtf8SplitBetweenFragments) {
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Text, "abc\xF4", false)).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Continuation, "\x90", false)).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(messageCount, 0);
}

// Code points of 2, 3 and 4 bytes split between 3 fragments at every pair of positions are reassembled.
TEST_F(WebSocketHandlerTest, CodePointsSplitBetweenFragments) {
  static constexpr std::string_view kText = "caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80";
  for (std::size_t cut1 = 0; cut1 <= kText.size(); ++cut1) {
    for (std::size_t cut2 = cut1; cut2 <= kText.size(); ++cut2) {
      (void)process(BuildUnmaskedFrame(Opcode::Text, kText.substr(0, cut1), false));
      (void)process(BuildUnmaskedFrame(Opcode::Continuation, kText.substr(cut1, cut2 - cut1), false));
      (void)process(BuildUnmaskedFrame(Opcode::Continuation, kText.substr(cut2), true));
      ASSERT_EQ(errorCount, 0) << cut1 << ' ' << cut2;
      ASSERT_EQ(lastMessage, kText) << cut1 << ' ' << cut2;
    }
  }
}

// The last fragment must complete the code point started by the previous one.
TEST_F(WebSocketHandlerTest, CodePointIncompleteAtTheEndOfTheMessage) {
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Text, "abc\xE2\x82", false)).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Continuation, "", true)).action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(messageCount, 0);
}

// Masked fragments are validated once unmasked: a code point split between two of them, then an invalid byte.
TEST_F(WebSocketHandlerTest, ServerSideInvalidUtf8FailsWithItsMaskedFragment) {
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> /*payload*/, bool /*isBinary*/) { messageCount++; };
  callbacks.onError = [this](CloseCode code, std::string_view /*message*/) {
    lastErrorCode = code;
    errorCount++;
  };
  WebSocketHandler serverHandler(config, std::move(callbacks));

  EXPECT_EQ(serverHandler.processInput(buf_bytes(BuildMaskedFrame(Opcode::Text, "caf\xC3", false))).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(serverHandler.processInput(buf_bytes(BuildMaskedFrame(Opcode::Continuation, "\xA9 ok", false))).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(serverHandler.processInput(buf_bytes(BuildMaskedFrame(Opcode::Continuation, "\xFF", false))).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(messageCount, 0);
}

TEST_F(WebSocketHandlerTest, Utf8OutOfRange) {
  // Codepoint > U+10FFFF (4-byte sequence: F4 90 80 80 would be U+110000)
  static constexpr char outOfRange[]{'\xF4', '\x90', '\x80', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(outOfRange), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8InvalidLeadingByte) {
  // Invalid leading byte (continuation byte without lead)
  static constexpr char invalidLead[]{'\x80', 'a'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(invalidLead), true, false);

  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// ============================================================================
// Input buffer management tests
// ============================================================================

TEST_F(WebSocketHandlerTest, InputBufferCarryOver) {
  // Build two frames
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, "First");
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "Second");

  // Send partial first frame, then complete first and start second
  RawBytes partial1;
  partial1.append(frame1.data(), 3);
  auto result1 = process(partial1);
  EXPECT_EQ(result1.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 0);

  // Send rest of first frame + complete second frame
  RawBytes rest;
  rest.append(frame1.data() + 3, frame1.size() - 3);
  rest.append(frame2.data(), frame2.size());
  (void)process(rest);

  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "Second");
}

// ============================================================================
// Payload too large tests
// ============================================================================

TEST_F(WebSocketHandlerTest, PayloadTooLargeError) {
  // Create handler with small max frame size
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxFrameSize = 100;
  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view /*message*/) {
    lastErrorCode = code;
    errorCount++;
  };
  auto limitedHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  // Build a frame with header indicating a very large payload
  RawBytes frame;
  frame.push_back(std::byte{0x82});  // FIN=1, opcode=binary
  frame.push_back(std::byte{127});   // 64-bit length indicator
  // Set length to a large value
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x01});  // 16MB+
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});

  auto result = limitedHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
}

// ============================================================================
// Ping truncation tests
// ============================================================================

TEST_F(WebSocketHandlerTest, SendPingTruncatesLongPayload) {
  WebSocketConfig config;
  config.isServerSide = true;
  auto serverHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  // Send ping with payload > 125 bytes
  std::byte longPayload[150];
  std::ranges::fill(longPayload, std::byte{'P'});

  EXPECT_TRUE(serverHandler->sendPing(longPayload));
  EXPECT_TRUE(serverHandler->hasPendingOutput());

  auto output = serverHandler->getPendingOutput();
  // Frame should be 2 (header) + 125 (truncated payload) = 127 bytes
  EXPECT_EQ(output.size(), 127);
}

// ============================================================================
// SetCallbacks tests
// ============================================================================

TEST_F(WebSocketHandlerTest, SetCallbacksAfterConstruction) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  int msgCount = 0;
  WebSocketCallbacks newCallbacks;
  newCallbacks.onMessage = [&msgCount](std::span<const std::byte> /*payload*/, bool /*isBinary*/) { msgCount++; };
  testHandler->setCallbacks(std::move(newCallbacks));

  // Process a message
  auto frame = BuildUnmaskedFrame(Opcode::Text, "test");
  (void)testHandler->processInput(buf_bytes(frame));

  EXPECT_EQ(msgCount, 1);
}

// ============================================================================
// Close initiated and then received tests
// ============================================================================

TEST_F(WebSocketHandlerTest, CloseInitiatedThenReceived) {
  // We send close first
  EXPECT_TRUE(handler->sendClose(CloseCode::Normal, "We close first"));
  EXPECT_TRUE(handler->isClosing());
  EXPECT_FALSE(handler->isCloseComplete());

  // Clear output
  auto output = handler->getPendingOutput();
  handler->onOutputWritten(output.size());

  // Peer responds with close
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::Normal, "Peer response");
  auto result = process(closeFrame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_TRUE(handler->isCloseComplete());
  EXPECT_EQ(closeCount, 1);
}

// ============================================================================
// RSV1 with compression tests
// ============================================================================

// ============================================================================
// Single-frame message too large (fast-path maxMessageSize check)
// ============================================================================

TEST_F(WebSocketHandlerTest, SingleFrameMessageTooLarge) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 10;

  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };

  handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  auto frame = BuildUnmaskedFrame(Opcode::Text, "This exceeds ten bytes limit");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_EQ(lastErrorMessage, "Message too large");
  EXPECT_TRUE(handler->hasPendingOutput());
}

TEST_F(WebSocketHandlerTest, SingleFrameMessageTooLargeWithoutOnError) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 10;

  handler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  auto frame = BuildUnmaskedFrame(Opcode::Text, "This exceeds ten bytes limit");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, SingleFrameBinaryMessageTooLarge) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 5;

  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };

  handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  auto frame = BuildUnmaskedFrame(Opcode::Binary, "123456789");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
}

TEST_F(WebSocketHandlerTest, SingleFrameMessageExactlyAtLimit) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 5;

  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };

  handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  auto frame = BuildUnmaskedFrame(Opcode::Text, "Hello");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello");
}

// ============================================================================
// maxMessageSize = max() (no practical limit) on fast path
// ============================================================================

TEST_F(WebSocketHandlerTest, MaxMessageSizeMaxAllowsAnySize) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = kNoLimit;

  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };

  handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  std::string largePayload(10000, 'X');
  auto frame = BuildUnmaskedFrame(Opcode::Binary, largePayload);
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage.size(), 10000);
}

// ============================================================================
// Fast path without onMessage callback
// ============================================================================

TEST_F(WebSocketHandlerTest, SingleFrameWithoutOnMessageCallback) {
  WebSocketConfig config;
  config.isServerSide = false;

  handler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  auto frame = BuildUnmaskedFrame(Opcode::Text, "Hello");
  auto result = process(frame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
}

// ============================================================================
// Truncated multibyte UTF-8 at end of buffer (ValidateMultibyteSequence)
// ============================================================================

TEST_F(WebSocketHandlerTest, Utf8TruncatedTwoByteAtEnd) {
  // 2-byte lead (0xC2) at end of buffer with no continuation byte
  // Hits: ValidateMultibyteSequence ptr + remaining > end
  std::string data = "Hello";
  data += '\xC2';
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, sv_bytes(data), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8TruncatedThreeByteAtEnd) {
  // 3-byte lead (0xE0) with only one continuation byte instead of two
  std::string data = "AB";
  data += '\xE0';
  data += '\xA0';
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, sv_bytes(data), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8TruncatedFourByteAtEnd) {
  // 4-byte lead (0xF0) with only two continuation bytes instead of three
  std::string data = "X";
  data += '\xF0';
  data += '\x90';
  data += '\x80';
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, sv_bytes(data), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// ============================================================================
// Fragmented text with invalid UTF-8 (completeMessage path)
// ============================================================================

TEST_F(WebSocketHandlerTest, FragmentedTextWithInvalidUtf8) {
  WebSocketConfig config;
  config.isServerSide = false;

  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };

  handler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Hello ", false);
  process(frag1);

  std::string invalidPayload;
  invalidPayload += '\xC0';
  invalidPayload += '\x80';
  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, invalidPayload, true);
  auto result = process(frag2);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(lastErrorMessage, "Invalid UTF-8 in text message");
}

TEST_F(WebSocketHandlerTest, FragmentedTextWithInvalidUtf8WithoutOnError) {
  WebSocketConfig config;
  config.isServerSide = false;

  handler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Hello ", false);
  (void)handler->processInput(buf_bytes(frag1));

  std::string invalidPayload;
  invalidPayload += '\xC0';
  invalidPayload += '\x80';
  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, invalidPayload, true);
  auto result = handler->processInput(buf_bytes(frag2));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

// ============================================================================
// Server-side masked fragmented frames (covers masked data frame path)
// ============================================================================

TEST_F(WebSocketHandlerTest, ServerSideReceivesMaskedFragmentedMessage) {
  WebSocketConfig config;
  config.isServerSide = true;

  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };

  auto serverHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  auto frag1 = BuildMaskedFrame(Opcode::Text, "Hello ", false);
  (void)serverHandler->processInput(buf_bytes(frag1));

  auto frag2 = BuildMaskedFrame(Opcode::Continuation, "World!", true);
  auto result = serverHandler->processInput(buf_bytes(frag2));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello World!");
}

// ============================================================================
// Masked empty control frame (server-side, covers branch False for masked &&
// !payload.empty())
// ============================================================================

TEST_F(WebSocketHandlerTest, ServerSideReceivesMaskedEmptyPing) {
  WebSocketConfig config;
  config.isServerSide = true;

  WebSocketCallbacks callbacks;
  callbacks.onPing = [this](std::span<const std::byte> payload) {
    lastPingPayload = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    pingCount++;
  };

  auto serverHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  RawBytes frame;
  MaskingKey mask = MakeMask(0x12, 0x34, 0x56, 0x78);
  BuildFrame(frame, Opcode::Ping, {}, true, true, mask);

  auto result = serverHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingCount, 1);
  EXPECT_TRUE(lastPingPayload.empty());
}

// ============================================================================
// Server-side masked ping with non-empty payload (covers control frame unmasking path)
// ============================================================================

TEST_F(WebSocketHandlerTest, ServerSideReceivesMaskedPingWithPayload) {
  WebSocketConfig config;
  config.isServerSide = true;

  WebSocketCallbacks callbacks;
  callbacks.onPing = [this](std::span<const std::byte> payload) {
    lastPingPayload = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    pingCount++;
  };

  auto serverHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  RawBytes frame;
  MaskingKey mask = MakeMask(0xAA, 0xBB, 0xCC, 0xDD);
  BuildFrame(frame, Opcode::Ping, sv_bytes("PING"), true, true, mask);

  auto result = serverHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingCount, 1);
  EXPECT_EQ(lastPingPayload, "PING");
}

// ============================================================================
// Server-side receives masked empty text message (single-frame fast path, empty payload)
// ============================================================================

TEST_F(WebSocketHandlerTest, ServerSideReceivesMaskedEmptyTextMessage) {
  WebSocketConfig config;
  config.isServerSide = true;

  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool isBinary) {
    lastMessageBinary = isBinary;
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };

  auto serverHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks));

  RawBytes frame;
  MaskingKey mask = MakeMask(0x11, 0x22, 0x33, 0x44);
  BuildFrame(frame, Opcode::Text, {}, true, true, mask);

  auto result = serverHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_TRUE(lastMessage.empty());
  EXPECT_FALSE(lastMessageBinary);
}

#ifdef AERONET_ENABLE_ZLIB

// ============================================================================
// Compressed text with invalid UTF-8 after decompression (completeMessage)
// ============================================================================

TEST_F(WebSocketHandlerTest, CompressedTextWithInvalidUtf8) {
  WebSocketConfig config;
  config.isServerSide = false;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  WebSocketCallbacks callbacks;
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks), deflateParams);

  // Compress invalid UTF-8 data
  DeflateContext ctx(deflateParams, DeflateConfig(), false);
  std::string invalidUtf8;
  invalidUtf8 += "Hello ";
  invalidUtf8 += '\xC0';
  invalidUtf8 += '\x80';
  RawBytes compressed;
  ASSERT_EQ(ctx.compress(sv_bytes(invalidUtf8), compressed), nullptr);

  RawBytes frame;
  BuildFrame(frame, Opcode::Text, buf_bytes(compressed), true, false, MaskingKey{}, true);

  auto result = compressHandler->processInput(buf_bytes(frame));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
  EXPECT_EQ(lastErrorMessage, "Invalid UTF-8 in text message");
}

// ============================================================================
// A compressed message decompressing beyond maxMessageSize is too big (1009), like an uncompressed one: its data is
// valid. One of exactly maxMessageSize bytes is delivered.
TEST_F(WebSocketHandlerTest, CompressedMessageDecompressingBeyondMaxMessageSize) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 100;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = true,
      .clientNoContextTakeover = true,
  };
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    messageCount++;
  };
  callbacks.onError = [this](CloseCode code, std::string_view message) {
    lastErrorCode = code;
    lastErrorMessage = std::string(message);
    errorCount++;
  };
  WebSocketHandler compressHandler(config, std::move(callbacks), deflateParams);
  DeflateContext ctx(deflateParams, DeflateConfig(), false);

  const auto compressedFrame = [&ctx](std::string_view message) {
    RawBytes compressed;
    EXPECT_EQ(ctx.compress(sv_bytes(message), compressed), nullptr);
    RawBytes frame;
    BuildFrame(frame, Opcode::Text, buf_bytes(compressed), true, false, MaskingKey{}, true);
    return frame;
  };

  const std::string largest(100, 'a');
  EXPECT_EQ(compressHandler.processInput(buf_bytes(compressedFrame(largest))).action,
            ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(lastMessage, largest);

  EXPECT_EQ(compressHandler.processInput(buf_bytes(compressedFrame(std::string(101, 'a')))).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_EQ(lastErrorMessage, "Message too large");
  EXPECT_EQ(messageCount, 1);
}

// Compression produces output larger than input (fallback to uncompressed)
// ============================================================================

TEST_F(WebSocketHandlerTest, CompressionFallbackWhenNotBeneficial) {
  WebSocketConfig config;
  config.isServerSide = true;
  config.deflateConfig.minCompressSize = 16;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = true,
      .clientNoContextTakeover = true,
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  // High-entropy data that doesn't compress well; >= minCompressSize so compression is attempted.
  // With noContextTakeover, deflate overhead exceeds savings for small incompressible data.
  // Binary: most of these bytes are above 0x7F, which a text message may not carry outside of UTF-8 sequences.
  std::string incompressible;
  for (int ch = 0; ch < 17; ++ch) {
    incompressible += static_cast<char>((ch * 37) + 97);
  }
  EXPECT_TRUE(compressHandler->sendBinary(sv_bytes(incompressible)));

  auto output = compressHandler->getPendingOutput();
  // First byte should NOT have RSV1 set (fell back to uncompressed)
  EXPECT_EQ(static_cast<uint8_t>(output[0]) & 0x40U, 0x00U);
}

TEST_F(WebSocketHandlerTest, RSV1AcceptedWithCompression) {
  // Create handler with deflate compression enabled
  WebSocketConfig config;
  config.isServerSide = false;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  int msgCount = 0;
  std::string receivedMessage;
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [&](std::span<const std::byte> payload, bool /*isBinary*/) {
    msgCount++;
    receivedMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks), deflateParams);

  // Create a compressed message
  DeflateContext ctx(deflateParams, DeflateConfig(), false);
  std::string_view original = "Hello, compressed world!";
  RawBytes compressed;
  ASSERT_EQ(ctx.compress(sv_bytes(original), compressed), nullptr);

  // Build frame with RSV1 set (compressed)
  RawBytes frame;
  bool shouldMask = false;
  MaskingKey mask{};
  BuildFrame(frame, Opcode::Text, buf_bytes(compressed), true, shouldMask, mask, true);  // RSV1=true

  auto result = compressHandler->processInput(buf_bytes(frame));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(msgCount, 1);
  EXPECT_EQ(receivedMessage, original);
}

TEST_F(WebSocketHandlerTest, SendTextWithCompression) {
  // Create handler with deflate compression enabled
  WebSocketConfig config;
  config.isServerSide = true;  // Server side doesn't mask
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  // Send a compressible message
  std::string largeText(500, 'X');  // Repetitive data compresses well
  EXPECT_TRUE(compressHandler->sendText(largeText));
  EXPECT_TRUE(compressHandler->hasPendingOutput());

  auto output = compressHandler->getPendingOutput();
  // Compressed output should be smaller than original
  EXPECT_LT(output.size(), largeText.size() + 2);

  // First byte should have RSV1 set (0x41 = FIN + RSV1 + Text)
  EXPECT_EQ(static_cast<uint8_t>(output[0]) & 0x40U, 0x40U);
}

TEST_F(WebSocketHandlerTest, SendBinaryWithCompression) {
  WebSocketConfig config;
  config.isServerSide = true;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  // Send compressible binary data
  std::byte binaryData[500];
  std::ranges::fill(binaryData, std::byte{0xAA});

  EXPECT_TRUE(compressHandler->sendBinary(binaryData));
  auto output = compressHandler->getPendingOutput();

  // Compressed should be smaller
  EXPECT_LT(output.size(), std::size(binaryData) + 2);
}

TEST_F(WebSocketHandlerTest, CompressionSkipsSmallPayloads) {
  WebSocketConfig config;
  config.isServerSide = true;
  config.deflateConfig.minCompressSize = 100;  // Don't compress small payloads
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  // Send small message
  EXPECT_TRUE(compressHandler->sendText("small"));
  auto output = compressHandler->getPendingOutput();

  // First byte should NOT have RSV1 set (not compressed)
  EXPECT_EQ(static_cast<uint8_t>(output[0]) & 0x40U, 0x00U);
}

TEST_F(WebSocketHandlerTest, DecompressionFailure) {
  WebSocketConfig config;
  config.isServerSide = false;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  CloseCode errorCode = CloseCode::Normal;
  WebSocketCallbacks callbacks;
  callbacks.onError = [&errorCode](CloseCode code, std::string_view /*message*/) { errorCode = code; };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks), deflateParams);

  // Build a frame with RSV1 (compressed) but with invalid compressed data
  RawBytes frame;
  frame.push_back(std::byte{0xC1});                              // FIN=1, RSV1=1, opcode=Text
  frame.push_back(std::byte{0x05});                              // MASK=0, length=5
  frame.append(reinterpret_cast<const std::byte*>("XXXXX"), 5);  // Invalid deflate data

  auto result = compressHandler->processInput(buf_bytes(frame));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, CompressedFragmentedMessage) {
  WebSocketConfig config;
  config.isServerSide = false;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  std::string receivedMessage;
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [&receivedMessage](std::span<const std::byte> payload, bool /*isBinary*/) {
    receivedMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks), deflateParams);

  // Compress full message
  DeflateContext ctx(deflateParams, DeflateConfig(), false);
  std::string_view original = "Hello, fragmented compressed world!";
  RawBytes compressed;
  ASSERT_EQ(ctx.compress(sv_bytes(original), compressed), nullptr);

  // Split into two fragments - RSV1 should only be set on first
  std::size_t half = compressed.size() / 2;

  RawBytes frag1;
  frag1.push_back(std::byte{0x41});  // FIN=0, RSV1=1, opcode=Text
  frag1.push_back(std::byte{static_cast<uint8_t>(half)});
  frag1.append(compressed.data(), half);

  RawBytes frag2;
  frag2.push_back(std::byte{0x80});  // FIN=1, RSV1=0, opcode=Continuation
  frag2.push_back(std::byte{static_cast<uint8_t>(compressed.size() - half)});
  frag2.append(compressed.data() + half, compressed.size() - half);

  (void)compressHandler->processInput(buf_bytes(frag1));
  auto result = compressHandler->processInput(buf_bytes(frag2));

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(receivedMessage, original);
}

// RSV1 tells whether a message is compressed on its first fragment only: set on a continuation frame, it fails the
// connection (RFC 7692 §6.1) instead of being ignored.
TEST_F(WebSocketHandlerTest, CompressedFragmentedMessageWithRsv1OnContinuation) {
  WebSocketConfig config;
  config.isServerSide = false;
  const DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };
  CloseCode errorCode{CloseCode::Normal};
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [this](std::span<const std::byte>, bool) { ++messageCount; };
  callbacks.onError = [&errorCode](CloseCode code, std::string_view) { errorCode = code; };
  auto compressHandler = std::make_unique<WebSocketHandler>(config, std::move(callbacks), deflateParams);

  DeflateContext ctx(deflateParams, DeflateConfig(), false);
  RawBytes compressed;
  ASSERT_EQ(ctx.compress(sv_bytes("Hello, fragmented compressed world!"), compressed), nullptr);
  const std::size_t half = compressed.size() / 2;

  RawBytes frames;
  frames.push_back(std::byte{0x41});  // FIN=0, RSV1=1, opcode=Text
  frames.push_back(std::byte{static_cast<uint8_t>(half)});
  frames.append(compressed.data(), half);
  frames.push_back(std::byte{0xC0});  // FIN=1, RSV1=1, opcode=Continuation
  frames.push_back(std::byte{static_cast<uint8_t>(compressed.size() - half)});
  frames.append(compressed.data() + half, compressed.size() - half);

  const auto result = compressHandler->processInput(buf_bytes(frames));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCode, CloseCode::ProtocolError);
  EXPECT_EQ(messageCount, 0);
}

#endif  // AERONET_ENABLE_ZLIB

// ============================================================================
// Overlong UTF-8 encoding tests
// ============================================================================

TEST_F(WebSocketHandlerTest, Utf8OverlongEncoding2Byte) {
  // 2-byte encoding for a character that fits in 1 byte (0x00 = NUL)
  // Valid encoding: 0x00, overlong: 0xC0 0x80
  static constexpr char overlong[]{'\xC0', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(overlong), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8OverlongEncoding3Byte) {
  // 3-byte encoding for a character that fits in 2 bytes (0x80)
  // Valid encoding: 0xC2 0x80, overlong: 0xE0 0x82 0x80
  static constexpr char overlong[]{'\xE0', '\x82', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(overlong), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf84ByteValid) {
  // Valid 4-byte sequence for U+1F600 (😀)
  static constexpr char valid4byte[]{'\xF0', '\x9F', '\x98', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(valid4byte), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
}

// ============================================================================
// Close code in callback test
// ============================================================================

TEST_F(WebSocketHandlerTest, CloseCodeInCallback) {
  // Verify that sending a close sets up the state correctly
  handler->sendClose(CloseCode::GoingAway, "Shutting down");
  EXPECT_TRUE(handler->isClosing());
  EXPECT_FALSE(handler->isCloseComplete());
}

// ============================================================================
// Config accessor tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ConfigAccessor) {
  WebSocketConfig config;
  config.isServerSide = true;
  config.maxMessageSize = 12345;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  EXPECT_TRUE(testHandler->config().isServerSide);
  EXPECT_EQ(testHandler->config().maxMessageSize, 12345);
}

// ============================================================================
// Close timeout tests
// ============================================================================

TEST_F(WebSocketHandlerTest, CloseTimeout_NotTimedOutInitially) {
  // Before close is initiated, should not be timed out
  EXPECT_FALSE(handler->hasCloseTimedOut());
}

TEST_F(WebSocketHandlerTest, CloseTimeout_NotTimedOutImmediatelyAfterClose) {
  handler->sendClose(CloseCode::Normal, "closing");
  // Immediately after, should not be timed out
  EXPECT_FALSE(handler->hasCloseTimedOut());
  EXPECT_TRUE(handler->isClosing());
}

TEST_F(WebSocketHandlerTest, CloseTimeout_TracksCloseInitiatedTime) {
  auto before = std::chrono::steady_clock::now();
  handler->sendClose(CloseCode::Normal, "closing");
  auto after = std::chrono::steady_clock::now();

  auto initiatedAt = handler->closeInitiatedAt();
  EXPECT_GE(initiatedAt, before);
  EXPECT_LE(initiatedAt, after);
}

TEST_F(WebSocketHandlerTest, CloseTimeout_WithVeryShortTimeout) {
  // Create a handler with a very short timeout
  WebSocketConfig config;
  config.isServerSide = false;
  config.closeTimeout = std::chrono::milliseconds{1};
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  testHandler->sendClose(CloseCode::Normal, "closing");

  // Sleep a bit to ensure timeout
  std::this_thread::sleep_for(std::chrono::milliseconds{5});

  EXPECT_TRUE(testHandler->hasCloseTimedOut());
}

TEST_F(WebSocketHandlerTest, CloseTimeout_ForceCloseOnTimeout) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.closeTimeout = std::chrono::milliseconds{1};
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  testHandler->sendClose(CloseCode::Normal, "closing");
  EXPECT_TRUE(testHandler->isClosing());
  EXPECT_FALSE(testHandler->isCloseComplete());

  // Wait for timeout
  std::this_thread::sleep_for(std::chrono::milliseconds{5});

  EXPECT_TRUE(testHandler->hasCloseTimedOut());

  // Force close
  testHandler->forceCloseOnTimeout();
  EXPECT_TRUE(testHandler->isCloseComplete());
}

TEST_F(WebSocketHandlerTest, CloseTimeout_NotTimedOutAfterCloseComplete) {
  handler->sendClose(CloseCode::Normal, "closing");

  // Complete the close handshake by receiving close from peer
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::Normal, "peer closing");
  auto result = process(closeFrame);

  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_TRUE(handler->isCloseComplete());

  // The connection closes now: closeTimeout only bounds its output still waiting for the peer.
  EXPECT_FALSE(handler->hasCloseTimedOut());
  EXPECT_TRUE(handler->hasCloseTimedOut(handler->closeInitiatedAt() + handler->config().closeTimeout));
}

TEST_F(WebSocketHandlerTest, InputEndsWithTheCloseFrameOfThePeer) {
  EXPECT_FALSE(handler->inputEnded());
  ASSERT_TRUE(handler->sendClose());
  EXPECT_FALSE(handler->inputEnded());  // the peer may send until its Close frame
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame);
  EXPECT_EQ(process(closeFrame).action, ProtocolProcessResult::Action::Close);
  EXPECT_TRUE(handler->inputEnded());

  // A failure sends a Close frame without waiting for the one of the peer.
  handler = makeRecordingHandler(WebSocketConfig{});
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Text, "unmasked")).action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(errorCount, 1);
  EXPECT_FALSE(handler->inputEnded());
}

TEST_F(WebSocketHandlerTest, PausedInputStopsAfterTheMessage) {
  WebSocketCallbacks callbacks = recordingCallbacks();
  callbacks.onMessage = [this](std::span<const std::byte> payload, bool /*isBinary*/) {
    lastMessage = std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
    ++messageCount;
    handler->pauseInput();
  };
  handler->setCallbacks(std::move(callbacks));
  // A message, a fragmented one, then a Ping: each call returns after the next message.
  const RawBytes first = BuildUnmaskedFrame(Opcode::Text, "first");
  RawBytes second = BuildUnmaskedFrame(Opcode::Text, "sec", false);
  second.append(BuildUnmaskedFrame(Opcode::Continuation, "ond"));
  RawBytes input = first;
  input.append(second);
  input.append(BuildUnmaskedFrame(Opcode::Ping, "p"));

  std::span<const std::byte> rest = buf_bytes(input);
  auto result = handler->processInput(rest);
  EXPECT_EQ(result.bytesConsumed, first.size());
  EXPECT_EQ(lastMessage, "first");
  rest = rest.subspan(result.bytesConsumed);
  result = handler->processInput(rest);
  EXPECT_EQ(result.bytesConsumed, second.size());
  EXPECT_EQ(lastMessage, "second");
  EXPECT_EQ(pingCount, 0);
  rest = rest.subspan(result.bytesConsumed);
  result = handler->processInput(rest);
  EXPECT_EQ(result.bytesConsumed, rest.size());
  EXPECT_EQ(pingCount, 1);
  EXPECT_EQ(messageCount, 2);
}

// ============================================================================
// Input buffer offset and compaction tests
// ============================================================================

TEST_F(WebSocketHandlerTest, InputBufferResetAfterFullConsumption) {
  // 1. Send incomplete frame → saved into _inputBuffer
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, "Hello");
  RawBytes partial;
  partial.append(frame1.data(), 3);
  auto result = process(partial);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 0);

  // 2. Send remainder → _inputBuffer has data and is fully consumed
  RawBytes rest;
  rest.append(frame1.data() + 3, frame1.size() - 3);
  result = process(rest);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello");

  // 3. Send another incomplete frame → hits the "previous data fully consumed, reset" branch
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "World");
  RawBytes partial2;
  partial2.append(frame2.data(), 3);
  result = process(partial2);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);

  // 4. Complete it
  RawBytes rest2;
  rest2.append(frame2.data() + 3, frame2.size() - 3);
  result = process(rest2);
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "World");
}

TEST_F(WebSocketHandlerTest, BytesConsumedZeroWhenOnlyCarryOverInspected) {
  // 1. Seed carry-over with an incomplete frame.
  auto frame = BuildUnmaskedFrame(Opcode::Text, "Hello");
  RawBytes firstPartial;
  firstPartial.append(frame.data(), 3);

  auto result = process(firstPartial);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, 0U);
  EXPECT_EQ(messageCount, 0);

  // 2. Provide a small additional chunk that is still not enough to complete the frame.
  //    processInput() now has carry-over and should report 0 consumed bytes from this call.
  RawBytes secondPartial;
  secondPartial.append(frame.data() + 3, 1);

  result = process(secondPartial);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, 0U);
  EXPECT_EQ(messageCount, 0);

  // 3. Finish the frame to verify normal progression after the carry-over-only step.
  RawBytes remainder;
  remainder.append(frame.data() + 4, frame.size() - 4);

  result = process(remainder);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "Hello");
}

TEST_F(WebSocketHandlerTest, InputBufferOffsetAdvancementWithoutMemmove) {
  // Build a complete frame (small) + an incomplete second frame
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, "A");
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "B");

  // 1. Send incomplete data so _inputBuffer gets populated
  RawBytes initial;
  initial.append(frame1.data(), frame1.size() - 1);
  process(initial);
  EXPECT_EQ(messageCount, 0);

  // 2. Send the rest of frame1 + full frame2 + an incomplete frame3 header
  auto frame3 = BuildUnmaskedFrame(Opcode::Text, "CCC");
  RawBytes batch;
  batch.append(frame1.data() + (frame1.size() - 1), 1);
  batch.append(frame2.data(), frame2.size());
  batch.append(frame3.data(), 1);  // Only 1 byte of frame3 header → incomplete
  auto result = process(batch);

  // frame1 and frame2 should be consumed, frame3 is incomplete
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);

  // 3. Finish frame3
  RawBytes frame3Rest;
  frame3Rest.append(frame3.data() + 1, frame3.size() - 1);
  result = process(frame3Rest);
  EXPECT_EQ(messageCount, 3);
  EXPECT_EQ(lastMessage, "CCC");
}

TEST_F(WebSocketHandlerTest, InputBufferCompactionWhenOffsetExceedsHalf) {
  // We need _inputBuffer to hold data, consume most of it, and leave a small
  // incomplete remainder so that _inputBufferOffset > size/2, triggering compaction.

  // Build a large first frame + a tiny second frame that will be split.
  std::string largePayload(200, 'X');
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, largePayload);
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "Z");

  // 1. Send most of frame1 (incomplete) to populate _inputBuffer
  RawBytes initial;
  initial.append(frame1.data(), frame1.size() - 1);
  process(initial);
  EXPECT_EQ(messageCount, 0);

  // 2. Send last byte of frame1 + beginning of frame2 (1 byte only)
  //    _inputBuffer now: [initial | lastByte | 1byte_of_frame2]
  //    After consuming frame1, offset ~ frame1.size() which is > half of total
  RawBytes batch;
  batch.append(frame1.data() + frame1.size() - 1, 1);
  batch.append(frame2.data(), 1);  // 1 byte → incomplete frame2
  auto result = process(batch);

  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, largePayload);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);

  // 3. Send rest of frame2
  RawBytes frame2Rest;
  frame2Rest.append(frame2.data() + 1, frame2.size() - 1);
  result = process(frame2Rest);
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "Z");
}

TEST_F(WebSocketHandlerTest, BytesConsumedCoversTheIncompleteFramePassedAgain) {
  // 1. An incomplete frame is not consumed: the caller keeps its bytes.
  auto frame1 = BuildUnmaskedFrame(Opcode::Text, "A");
  RawBytes firstPartial;
  firstPartial.append(frame1.data(), frame1.size() - 1);
  auto result = handler->processInput(buf_bytes(firstPartial));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, 0U);
  EXPECT_EQ(messageCount, 0);

  // 2. The caller passes these bytes again, followed by the rest of frame1 and a full second frame.
  auto frame2 = BuildUnmaskedFrame(Opcode::Text, "B");
  RawBytes batch;
  batch.append(frame1.data(), frame1.size());
  batch.append(frame2.data(), frame2.size());

  result = handler->processInput(buf_bytes(batch));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, batch.size());
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "B");
}

// Regression: a frame received in two reads (a frame bigger than the loopback MSS is always split) was processed
// twice. The handler copied the incomplete frame into an internal buffer while reporting it as not consumed, so the
// server passed these bytes again: the message was corrupted and the bytes after it were parsed as a bogus frame,
// closing the connection with a protocol error.
TEST_F(WebSocketHandlerTest, FrameSplitAcrossReadsIsDeliveredOnce) {
  std::string payload(70000, '\0');
  for (std::size_t pos = 0; pos < payload.size(); ++pos) {
    payload[pos] = static_cast<char>('a' + (pos % 26));
  }
  auto frame = BuildUnmaskedFrame(Opcode::Text, payload);
  auto nextFrame = BuildUnmaskedFrame(Opcode::Text, "next");
  constexpr std::size_t kFirstReadSize = 65483;  // loopback MSS

  RawBytes firstRead;
  firstRead.append(frame.data(), kFirstReadSize);
  auto result = process(firstRead);
  EXPECT_EQ(result.bytesConsumed, 0U);
  EXPECT_EQ(messageCount, 0);

  RawBytes secondRead;
  secondRead.append(frame.data() + kFirstReadSize, frame.size() - kFirstReadSize);
  result = process(secondRead);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, payload);
  EXPECT_EQ(errorCount, 0);
  EXPECT_FALSE(handler->hasPendingOutput());

  result = process(nextFrame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "next");
  EXPECT_EQ(errorCount, 0);
}

TEST_F(WebSocketHandlerTest, ForceCloseOnTimeout_NoOpIfNotClosing) {
  // forceCloseOnTimeout should do nothing if not in CloseSent state
  handler->forceCloseOnTimeout();
  EXPECT_FALSE(handler->isClosing());
  EXPECT_FALSE(handler->isCloseComplete());
}

// ============================================================================
// Callback-not-set branch coverage tests
// ============================================================================

TEST_F(WebSocketHandlerTest, ProtocolErrorWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  // Reserved opcode triggers ProtocolError
  RawBytes frame;
  frame.push_back(std::byte{0x83});  // FIN=1, opcode=3 (reserved)
  frame.push_back(std::byte{0x00});

  auto result = testHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, PayloadTooLargeWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxFrameSize = 100;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  RawBytes frame;
  frame.push_back(std::byte{0x82});  // FIN=1, opcode=binary
  frame.push_back(std::byte{127});   // 64-bit length indicator
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x01});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});
  frame.push_back(std::byte{0x00});

  auto result = testHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, UnexpectedContinuationWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  auto frame = BuildUnmaskedFrame(Opcode::Continuation, "data", true);
  auto result = testHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, ExpectedContinuationWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  // Start a fragment
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, "Start", false);
  (void)testHandler->processInput(buf_bytes(frag1));
  auto newMsg = BuildUnmaskedFrame(Opcode::Binary, "New", true);
  auto result = testHandler->processInput(buf_bytes(newMsg));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, InvalidUtf8WithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  static constexpr char invalidUtf8[]{'\xC0', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(invalidUtf8), true, false);

  auto result = testHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, MessageTooLargeWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 100;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  std::string largePayload(60, 'X');
  auto frag1 = BuildUnmaskedFrame(Opcode::Text, largePayload, false);
  (void)testHandler->processInput(buf_bytes(frag1));

  auto frag2 = BuildUnmaskedFrame(Opcode::Continuation, largePayload, true);
  auto result = testHandler->processInput(buf_bytes(frag2));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

TEST_F(WebSocketHandlerTest, PongWithoutOnPongCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  auto testHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks());

  RawBytes frame;
  BuildFrame(frame, Opcode::Pong, sv_bytes("pong"), true, false);

  auto result = testHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
}

// ============================================================================
// UTF-8 validation edge case: 5-byte lead and SIMD path
// ============================================================================

TEST_F(WebSocketHandlerTest, Utf8Invalid5ByteLeadByte) {
  // 0xF8 starts a 5-byte sequence which is invalid in RFC 3629 UTF-8
  static constexpr char invalid5byte[]{'\xF8', '\x80', '\x80', '\x80', '\x80'};
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, container_bytes(invalid5byte), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

TEST_F(WebSocketHandlerTest, Utf8InvalidWithinSimdChunk) {
  // 15 ASCII bytes + invalid 5-byte lead (0xF8) within a SIMD 16-byte window
  std::string data(15, 'A');
  data += '\xF8';
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, sv_bytes(data), true, false);

  auto result = process(frame);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::InvalidPayloadData);
}

// ============================================================================
// sendClose when already closed
// ============================================================================

TEST_F(WebSocketHandlerTest, SendCloseWhenAlreadyClosed) {
  handler->onTransportClosing();
  EXPECT_TRUE(handler->isCloseComplete());

  EXPECT_FALSE(handler->sendClose(CloseCode::Normal, "too late"));
}

// ============================================================================
// Compression: client-side send and decompression failure without callback
// ============================================================================

#ifdef AERONET_ENABLE_ZLIB

TEST_F(WebSocketHandlerTest, ClientSideSendWithCompression) {
  WebSocketConfig config;
  config.isServerSide = false;  // Client side masks output
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  std::string largeText(500, 'X');
  EXPECT_TRUE(compressHandler->sendText(largeText));

  auto output = compressHandler->getPendingOutput();
  ASSERT_GE(output.size(), 2);
  // Client-side: mask bit should be set
  EXPECT_TRUE((static_cast<uint8_t>(output[1]) & 0x80U) != 0);
  // RSV1 should be set (compressed)
  EXPECT_EQ(static_cast<uint8_t>(output[0]) & 0x40U, 0x40U);
}

TEST_F(WebSocketHandlerTest, DecompressionFailureWithoutOnErrorCallback) {
  WebSocketConfig config;
  config.isServerSide = false;
  DeflateNegotiatedParams deflateParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = false,
      .clientNoContextTakeover = false,
  };

  // No onError callback
  auto compressHandler = std::make_unique<WebSocketHandler>(config, WebSocketCallbacks(), deflateParams);

  // Frame with RSV1 (compressed) but invalid deflate data
  RawBytes frame;
  frame.push_back(std::byte{0xC1});                              // FIN=1, RSV1=1, opcode=Text
  frame.push_back(std::byte{0x05});                              // MASK=0, length=5
  frame.append(reinterpret_cast<const std::byte*>("XXXXX"), 5);  // Invalid deflate data

  auto result = compressHandler->processInput(buf_bytes(frame));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
}

#endif  // AERONET_ENABLE_ZLIB

// ============================================================================
// Client-side masking tests
// ============================================================================

namespace {
// Helper: parse the first frame from a handler's pending output.
FrameParseResult ParseOutputFrame(WebSocketHandler& handler) {
  auto pending = handler.getPendingOutput();
  // Client sends masked frames → ParseFrame needs isServerSide=true (expects masking).
  // Server sends unmasked frames → ParseFrame needs isServerSide=false.
  const bool expectMasked = !handler.config().isServerSide;
  return ParseFrame(pending, kNoLimit, /*isServerSide=*/expectMasked, /*allowRsv1=*/false);
}
}  // namespace

TEST(WebSocketClientMaskingTest, OutgoingFrameIsMasked) {
  auto clientHandler = CreateClientWebSocketHandler();
  EXPECT_TRUE(clientHandler->sendText("Hello"));

  auto frame = ParseOutputFrame(*clientHandler);
  EXPECT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_TRUE(frame.header.masked);
  EXPECT_NE(frame.header.maskingKey, MaskingKey{0});
}

TEST(WebSocketClientMaskingTest, ServerSideFrameIsNotMasked) {
  auto serverHandler = CreateServerWebSocketHandler();
  EXPECT_TRUE(serverHandler->sendText("Hello"));

  auto frame = ParseOutputFrame(*serverHandler);
  EXPECT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_FALSE(frame.header.masked);
}

TEST(WebSocketClientMaskingTest, SuccessiveFramesHaveDifferentMaskingKeys) {
  auto clientHandler = CreateClientWebSocketHandler();

  clientHandler->sendText("First");
  auto frame1 = ParseOutputFrame(*clientHandler);
  clientHandler->onOutputWritten(clientHandler->getPendingOutput().size());

  clientHandler->sendText("Second");
  auto frame2 = ParseOutputFrame(*clientHandler);

  EXPECT_EQ(frame1.status, FrameParseResult::Status::Complete);
  EXPECT_EQ(frame2.status, FrameParseResult::Status::Complete);
  EXPECT_TRUE(frame1.header.masked);
  EXPECT_TRUE(frame2.header.masked);
  EXPECT_NE(frame1.header.maskingKey, frame2.header.maskingKey);
}

TEST(WebSocketClientMaskingTest, MovedHandlerRetainsMaskingState) {
  auto clientHandler = CreateClientWebSocketHandler();
  clientHandler->sendText("Before move");
  auto frame1 = ParseOutputFrame(*clientHandler);
  clientHandler->onOutputWritten(clientHandler->getPendingOutput().size());

  WebSocketHandler movedHandler(std::move(*clientHandler));
  movedHandler.sendText("After move");
  auto frame2 = ParseOutputFrame(movedHandler);

  EXPECT_TRUE(frame1.header.masked);
  EXPECT_TRUE(frame2.header.masked);
  EXPECT_NE(frame1.header.maskingKey, frame2.header.maskingKey);
}

// ============================================================================
// Idle and close timeouts
// ============================================================================

namespace {

using Clock = std::chrono::steady_clock;
using Timeout = WebSocketHandler::Timeout;

// Opcode of the first frame queued in the output of 'handler'.
Opcode FirstOutputOpcode(const WebSocketHandler& handler) {
  const auto pending = handler.getPendingOutput();
  return static_cast<Opcode>(std::to_integer<uint8_t>(pending[0]) & 0x0FU);
}

}  // namespace

TEST(WebSocketHandlerTimeoutTest, IdleConnectionIsPingedThenClosed) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::seconds{60};
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  // After half of the idle timeout, the check sends a Ping.
  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), lastActivity + std::chrono::seconds{30});
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{29}, lastActivity), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{30}, lastActivity), Timeout::None);
  ASSERT_TRUE(handler.hasPendingOutput());
  EXPECT_EQ(FirstOutputOpcode(handler), Opcode::Ping);
  handler.onOutputWritten(handler.getPendingOutput().size());

  // A single Ping per idle period: the next check is the idle timeout itself.
  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), lastActivity + std::chrono::seconds{60});
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{45}, lastActivity), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{60}, lastActivity), Timeout::Idle);
}

TEST(WebSocketHandlerTimeoutTest, ActivityStartsANewIdlePeriod) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::seconds{60};
  WebSocketHandler handler(config);
  const auto start = Clock::now();

  EXPECT_EQ(handler.checkTimeouts(start + std::chrono::seconds{30}, start), Timeout::None);
  ASSERT_TRUE(handler.hasPendingOutput());
  handler.onOutputWritten(handler.getPendingOutput().size());

  // The Pong arrives: the connection is active again, and will be pinged again after its next idle half-period.
  const auto pongTime = start + std::chrono::seconds{31};
  EXPECT_EQ(handler.nextTimeoutCheck(pongTime), pongTime + std::chrono::seconds{30});
  EXPECT_EQ(handler.checkTimeouts(start + std::chrono::seconds{60}, pongTime), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_EQ(handler.checkTimeouts(pongTime + std::chrono::seconds{30}, pongTime), Timeout::None);
  ASSERT_TRUE(handler.hasPendingOutput());
  EXPECT_EQ(FirstOutputOpcode(handler), Opcode::Ping);
}

TEST(WebSocketHandlerTimeoutTest, NoPingWithoutAutoPing) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::seconds{10};
  config.autoPing = false;
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), lastActivity + std::chrono::seconds{10});
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{9}, lastActivity), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::seconds{10}, lastActivity), Timeout::Idle);
}

TEST(WebSocketHandlerTimeoutTest, IdleTimeoutDisabled) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::milliseconds::max();
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), Clock::time_point::max());
  EXPECT_EQ(handler.checkTimeouts(lastActivity + std::chrono::hours{24}, lastActivity), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
}

TEST(WebSocketHandlerTimeoutTest, CloseTimeoutElapsesWithoutPeerClose) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::seconds{60};
  config.closeTimeout = std::chrono::seconds{5};
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  ASSERT_TRUE(handler.sendClose(CloseCode::GoingAway, "bye"));
  handler.onOutputWritten(handler.getPendingOutput().size());
  const auto closeSent = handler.closeInitiatedAt();

  // The close timeout comes first, and no Ping is sent during the close handshake.
  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), closeSent + std::chrono::seconds{5});
  EXPECT_EQ(handler.checkTimeouts(closeSent + std::chrono::seconds{4}, lastActivity), Timeout::None);
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_EQ(handler.checkTimeouts(closeSent + std::chrono::seconds{5}, lastActivity), Timeout::Close);
}

TEST(WebSocketHandlerTimeoutTest, CloseTimeoutAppliesWithoutIdleTimeout) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::milliseconds::max();
  config.closeTimeout = std::chrono::milliseconds{200};
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  ASSERT_TRUE(handler.sendClose());
  const auto closeSent = handler.closeInitiatedAt();
  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), closeSent + std::chrono::milliseconds{200});
  EXPECT_EQ(handler.checkTimeouts(closeSent + std::chrono::milliseconds{200}, lastActivity), Timeout::Close);
}

TEST(WebSocketHandlerTimeoutTest, CloseTimeoutBoundsTheAnswerToTheCloseFrameOfThePeer) {
  WebSocketConfig config;
  config.idleTimeout = std::chrono::milliseconds::max();
  config.closeTimeout = std::chrono::milliseconds{200};
  WebSocketHandler handler(config);
  const auto lastActivity = Clock::now();

  // Answered, the Close frame of the peer ends the handshake: the answer waits for a peer that stopped reading.
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::Normal, "bye", true, MaskingKey{0x12345678U});
  EXPECT_EQ(handler.processInput(buf_bytes(closeFrame)).action, ProtocolProcessResult::Action::Close);
  ASSERT_TRUE(handler.isCloseComplete());
  ASSERT_TRUE(handler.hasPendingOutput());
  const auto answeredAt = handler.closeInitiatedAt();
  EXPECT_GE(answeredAt, lastActivity);
  EXPECT_EQ(handler.nextTimeoutCheck(lastActivity), answeredAt + std::chrono::milliseconds{200});
  EXPECT_EQ(handler.checkTimeouts(answeredAt + std::chrono::milliseconds{199}, lastActivity), Timeout::None);
  EXPECT_EQ(handler.checkTimeouts(answeredAt + std::chrono::milliseconds{200}, lastActivity), Timeout::Close);
  EXPECT_FALSE(handler.onSweep(answeredAt + std::chrono::milliseconds{200}, false));
}

// ============================================================================
// Large payloads echoed from the received input, without copy
// ============================================================================

namespace {

constexpr MaskingKey kClientMask = 0x78563412U;

// Distinct, valid UTF-8 (ASCII) payload of 'size' bytes, varying with 'seed'.
std::string MakeEchoPayload(std::size_t size, std::size_t seed = 0) {
  std::string payload(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    payload[idx] = static_cast<char>('a' + ((idx + seed) % 26));
  }
  return payload;
}

RawBytes ClientFrame(Opcode opcode, std::string_view payload) {
  RawBytes frame;
  BuildFrame(frame, opcode, sv_bytes(payload), true, true, kClientMask);
  return frame;
}

std::string ServerFrameBytes(Opcode opcode, std::string_view payload) {
  RawBytes frame;
  BuildFrame(frame, opcode, sv_bytes(payload), true, false);
  return {reinterpret_cast<const char*>(frame.data()), frame.size()};
}

// Server handler sending back each received message (echo), with the payload given to onMessage unless 'echoCopy'.
struct EchoServer {
  explicit EchoServer(bool echoCopy = false, WebSocketConfig config = {}) {
    config.isServerSide = true;
    handler = std::make_unique<WebSocketHandler>(std::move(config));
    handler->setCallbacks(WebSocketCallbacks{
        .onMessage =
            [this, echoCopy](std::span<const std::byte> payload, bool isBinary) {
              ++nbMessages;
              std::string copy;
              if (echoCopy) {
                copy.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
                payload = sv_bytes(copy);
              }
              if (isBinary) {
                handler->sendBinary(payload);
              } else {
                handler->sendText(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
              }
              if (closeAfterEcho) {
                handler->sendClose(CloseCode::GoingAway);
              }
            },
        .onPing = {},
        .onPong = {},
        .onClose = {},
        .onError = {},
    });
  }

  std::unique_ptr<WebSocketHandler> handler;
  int nbMessages{0};
  bool closeAfterEcho{false};
};

std::size_t TotalSize(std::span<const std::string_view> fragments) {
  std::size_t total = 0;
  for (std::string_view fragment : fragments) {
    total += fragment.size();
  }
  return total;
}

// Writes all the pending output of 'handler' like the server does: gathers its fragments, then reports them written.
std::string WriteAllOutput(WebSocketHandler& handler) {
  StringViewBuffer fragments;
  std::string written;
  while (handler.hasPendingOutput()) {
    handler.getPendingOutputFragments(fragments);
    for (std::string_view fragment : fragments) {
      written.append(fragment);
    }
    handler.onOutputWritten(TotalSize(fragments));
  }
  return written;
}

}  // namespace

TEST(WebSocketInputPayloadTest, LargeEchoIsSentFromInput) {
  EchoServer server;
  const std::string payload = MakeEchoPayload(64UL * 1024UL);
  RawBytes input = ClientFrame(Opcode::Binary, payload);

  const auto result = server.handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_TRUE(result.outputRefersToInput);
  EXPECT_EQ(server.nbMessages, 1);

  // The frame header is buffered, the payload is sent from the input, where it was unmasked.
  StringViewBuffer fragments;
  server.handler->getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 2U);
  EXPECT_EQ(fragments.data()[0].size(), 10U);
  EXPECT_EQ(static_cast<const void*>(fragments.data()[1].data()),
            static_cast<const void*>(input.data() + input.size() - payload.size()));
  EXPECT_EQ(fragments.data()[1], payload);
  EXPECT_EQ(server.handler->pendingOutputSize(), 10U + payload.size());
  EXPECT_EQ(server.handler->getPendingOutput().size(), 10U);

  EXPECT_EQ(WriteAllOutput(*server.handler), ServerFrameBytes(Opcode::Binary, payload));

  // Nothing left to copy.
  server.handler->releaseInput();
  EXPECT_FALSE(server.handler->hasPendingOutput());
}

TEST(WebSocketInputPayloadTest, UnsentPartIsCopiedOnRelease) {
  // Written up to the middle of the payload, of the header, or nothing written at all.
  for (const std::size_t writtenBytes : {std::size_t{1010}, std::size_t{3}, std::size_t{0}}) {
    EchoServer server;
    const std::string payload = MakeEchoPayload(20000, writtenBytes);
    RawBytes input = ClientFrame(Opcode::Text, payload);

    ASSERT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
    if (writtenBytes != 0) {
      server.handler->onOutputWritten(writtenBytes);
    }
    const std::string expected = ServerFrameBytes(Opcode::Text, payload).substr(writtenBytes);
    EXPECT_EQ(server.handler->pendingOutputSize(), expected.size());

    server.handler->releaseInput();
    // The input may now be reused: the output no longer refers to it.
    std::ranges::fill(input, std::byte{0});
    StringViewBuffer fragments;
    server.handler->getPendingOutputFragments(fragments);
    EXPECT_EQ(fragments.size(), 1U);
    EXPECT_EQ(WriteAllOutput(*server.handler), expected) << writtenBytes;
  }
}

TEST(WebSocketInputPayloadTest, SmallEchoIsCopied) {
  EchoServer server;
  const std::string payload = MakeEchoPayload(4095);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);

  const auto result = server.handler->processInput(buf_bytes(input));
  EXPECT_FALSE(result.outputRefersToInput);
  StringViewBuffer fragments;
  server.handler->getPendingOutputFragments(fragments);
  EXPECT_EQ(fragments.size(), 1U);
  EXPECT_EQ(WriteAllOutput(*server.handler), ServerFrameBytes(Opcode::Binary, payload));
}

TEST(WebSocketInputPayloadTest, PayloadOutsideOfInputIsCopied) {
  EchoServer server(/*echoCopy=*/true);
  const std::string payload = MakeEchoPayload(10000);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);

  EXPECT_FALSE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  EXPECT_EQ(WriteAllOutput(*server.handler), ServerFrameBytes(Opcode::Binary, payload));
}

TEST(WebSocketInputPayloadTest, FramesQueuedAfterAnInputPayloadKeepTheirOrder) {
  EchoServer server;
  const std::string first = MakeEchoPayload(8192, 1);
  const std::string second = MakeEchoPayload(5000, 2);
  RawBytes input = ClientFrame(Opcode::Binary, first);
  const RawBytes ping = ClientFrame(Opcode::Ping, "ping");
  const RawBytes text = ClientFrame(Opcode::Text, second);
  input.append(ping.data(), ping.size());
  input.append(text.data(), text.size());

  // The Pong and the second echo are queued after the first echo, whose payload is copied first. The second one, last
  // in the output, is sent from the input.
  const auto result = server.handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_TRUE(result.outputRefersToInput);
  EXPECT_EQ(server.nbMessages, 2);
  EXPECT_EQ(WriteAllOutput(*server.handler), ServerFrameBytes(Opcode::Binary, first) +
                                                 ServerFrameBytes(Opcode::Pong, "ping") +
                                                 ServerFrameBytes(Opcode::Text, second));
}

TEST(WebSocketInputPayloadTest, CloseQueuedAfterAnInputPayloadKeepsItsOrder) {
  EchoServer server;
  server.closeAfterEcho = true;
  const std::string payload = MakeEchoPayload(6000);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);

  EXPECT_FALSE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::GoingAway);
  EXPECT_EQ(WriteAllOutput(*server.handler),
            ServerFrameBytes(Opcode::Binary, payload) +
                std::string(reinterpret_cast<const char*>(closeFrame.data()), closeFrame.size()));
}

TEST(WebSocketInputPayloadTest, ClientSideNeverSendsFromInput) {
  // Client frames are masked: their payload needs a copy.
  WebSocketConfig config;
  config.isServerSide = false;
  WebSocketHandler client(config);
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [&client](std::span<const std::byte> payload, bool /*isBinary*/) {
    client.sendBinary(payload);
  };
  client.setCallbacks(std::move(callbacks));
  const std::string payload = MakeEchoPayload(10000);
  RawBytes input;
  BuildFrame(input, Opcode::Binary, sv_bytes(payload), true, false);

  EXPECT_FALSE(client.processInput(buf_bytes(input)).outputRefersToInput);
  const auto frame = ParseFrame(client.getPendingOutput(), kNoLimit, /*isServerSide=*/true, false);
  ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_TRUE(frame.header.masked);
  EXPECT_EQ(frame.payload.size(), payload.size());
}

TEST(WebSocketInputPayloadTest, DrainOutputBufferIncludesInputPayload) {
  EchoServer server;
  const std::string payload = MakeEchoPayload(9000);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);
  const RawBytes otherInput = ClientFrame(Opcode::Binary, payload);
  const std::string expected = ServerFrameBytes(Opcode::Binary, payload);

  ASSERT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  HttpMessageData dest;
  EXPECT_TRUE(server.handler->drainOutputBuffer(dest));
  EXPECT_FALSE(server.handler->hasPendingOutput());
  EXPECT_EQ(dest.firstBuffer(), expected);

  // Only the payload left: its header (16-bit length) was written.
  ASSERT_TRUE(server.handler->processInput(buf_bytes(otherInput)).outputRefersToInput);
  server.handler->onOutputWritten(4);
  EXPECT_EQ(server.handler->getPendingOutput().size(), payload.size());
  HttpMessageData rest;
  EXPECT_TRUE(server.handler->drainOutputBuffer(rest));
  EXPECT_EQ(rest.firstBuffer(), payload);
  EXPECT_FALSE(server.handler->drainOutputBuffer(rest));
}

TEST(WebSocketInputPayloadTest, TransportClosingDropsInputPayload) {
  EchoServer server;
  const std::string payload = MakeEchoPayload(9000);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);

  ASSERT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  server.handler->onTransportClosing();
  EXPECT_EQ(server.handler->pendingOutputSize(), 4U);  // the frame header (16-bit length)
  server.handler->discardPendingOutput();
  EXPECT_FALSE(server.handler->hasPendingOutput());
}

TEST(WebSocketInputPayloadTest, SendOutsideOfProcessInputIsCopied) {
  EchoServer server;
  const std::string payload = MakeEchoPayload(9000);
  const RawBytes input = ClientFrame(Opcode::Binary, payload);
  ASSERT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  server.handler->releaseInput();
  (void)WriteAllOutput(*server.handler);

  // The span of the processed input is forgotten after processInput(): a later send of the same bytes copies them.
  EXPECT_TRUE(server.handler->sendBinary(
      std::span<const std::byte>(input.data() + input.size() - payload.size(), payload.size())));
  StringViewBuffer fragments;
  server.handler->getPendingOutputFragments(fragments);
  EXPECT_EQ(fragments.size(), 1U);
}

// ============================================================================
// Masked payloads, unmasked in the same pass as validated or copied
// ============================================================================

namespace {

// Server handler recording the messages it receives.
struct RecordingServer {
  RecordingServer() {
    WebSocketConfig config;
    config.isServerSide = true;
    WebSocketCallbacks callbacks;
    callbacks.onMessage = [this](std::span<const std::byte> payload, bool isBinary) {
      messages.emplace_back(reinterpret_cast<const char*>(payload.data()), payload.size());
      lastIsBinary = isBinary;
    };
    callbacks.onError = [this](CloseCode code, std::string_view /*message*/) { lastError = code; };
    handler = std::make_unique<WebSocketHandler>(std::move(config), std::move(callbacks));
  }

  std::unique_ptr<WebSocketHandler> handler;
  vector<std::string> messages;
  CloseCode lastError{CloseCode::Normal};
  bool lastIsBinary{false};
};

// Valid UTF-8 of exactly 'size' bytes, mixing 1, 2, 3 and 4-byte characters.
std::string MakeMultibyteText(std::size_t size) {
  static constexpr std::string_view kChars[]{"a", "\xC3\xA9", "\xE4\xB8\xAD", "\xF0\x9F\x8C\x8D"};
  std::string text;
  for (std::size_t charPos = 0; text.size() < size; ++charPos) {
    const std::string_view ch = kChars[charPos % std::size(kChars)];
    text += ch.size() <= size - text.size() ? ch : "b";
  }
  return text;
}

}  // namespace

TEST(WebSocketMaskedPayloadTest, MaskedTextOfEverySize) {
  RecordingServer server;
  for (std::size_t size = 0; size <= 160; ++size) {
    const std::string text = MakeMultibyteText(size);
    const RawBytes input = ClientFrame(Opcode::Text, text);
    ASSERT_EQ(server.handler->processInput(buf_bytes(input)).action, ProtocolProcessResult::Action::Continue);
    ASSERT_EQ(server.messages.size(), size + 1);
    EXPECT_EQ(server.messages.back(), text) << size;
    EXPECT_FALSE(server.lastIsBinary);
  }
}

TEST(WebSocketMaskedPayloadTest, MaskedLargeText) {
  RecordingServer server;
  const std::string text = MakeMultibyteText((1UL << 20U) + 7U);
  const RawBytes input = ClientFrame(Opcode::Text, text);
  EXPECT_EQ(server.handler->processInput(buf_bytes(input)).bytesConsumed, input.size());
  ASSERT_EQ(server.messages.size(), 1U);
  EXPECT_EQ(server.messages.front(), text);
}

TEST(WebSocketMaskedPayloadTest, MaskedInvalidTextIsRejected) {
  // Invalid only once unmasked: a truncated character at the end, after a few SIMD blocks.
  for (const std::size_t size : {std::size_t{1}, std::size_t{17}, std::size_t{100}}) {
    RecordingServer server;
    std::string text = MakeMultibyteText(size - 1);
    text += '\xE4';
    const RawBytes input = ClientFrame(Opcode::Text, text);
    EXPECT_EQ(server.handler->processInput(buf_bytes(input)).action, ProtocolProcessResult::Action::Close);
    EXPECT_TRUE(server.messages.empty());
    EXPECT_EQ(server.lastError, CloseCode::InvalidPayloadData) << size;
  }
}

TEST(WebSocketMaskedPayloadTest, MaskedFragmentsOfVariousSizes) {
  // Each fragment has its own masking key, starting over at its first byte.
  static constexpr std::size_t kFragmentSizes[]{1, 0, 3, 7, 16, 31, 33, 4099, 5};
  for (const Opcode opcode : {Opcode::Binary, Opcode::Text}) {
    RecordingServer server;
    const std::string message =
        MakeMultibyteText(std::accumulate(std::begin(kFragmentSizes), std::end(kFragmentSizes), std::size_t{0}));
    RawBytes input;
    std::size_t pos = 0;
    for (std::size_t idx = 0; idx < std::size(kFragmentSizes); ++idx) {
      const bool fin = idx + 1 == std::size(kFragmentSizes);
      BuildFrame(input, idx == 0 ? opcode : Opcode::Continuation, sv_bytes(message.substr(pos, kFragmentSizes[idx])),
                 fin, true, kClientMask + static_cast<MaskingKey>(idx * 0x01010101U));
      pos += kFragmentSizes[idx];
    }
    EXPECT_EQ(server.handler->processInput(buf_bytes(input)).bytesConsumed, input.size());
    ASSERT_EQ(server.messages.size(), 1U);
    EXPECT_EQ(server.messages.front(), message);
    EXPECT_EQ(server.lastIsBinary, opcode == Opcode::Binary);
  }
}

TEST(WebSocketMaskedPayloadTest, MaskedControlFramePayload) {
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketCallbacks callbacks;
  std::string pingPayload;
  callbacks.onPing = [&pingPayload](std::span<const std::byte> payload) {
    pingPayload.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
  };
  WebSocketHandler handler(config, std::move(callbacks));
  const std::string payload = MakeEchoPayload(kMaxControlFramePayload);
  const RawBytes input = ClientFrame(Opcode::Ping, payload);

  EXPECT_EQ(handler.processInput(buf_bytes(input)).action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(pingPayload, payload);
  EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Pong, payload));
}

#ifdef AERONET_ENABLE_ZLIB

namespace {

DeflateNegotiatedParams NoContextTakeoverParams() {
  return DeflateNegotiatedParams{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = true,
      .clientNoContextTakeover = true,
  };
}

// Mixed content: compressible text with pseudo-random bytes, so that the compressed size varies a lot with the size.
std::string MakeMixedText(std::size_t size) {
  std::string text(size, '\0');
  uint32_t state = 42;
  for (std::size_t idx = 0; idx < size; ++idx) {
    state = (state * 1103515245U) + 12345U;
    text[idx] = (idx % 64) < 40 ? static_cast<char>('a' + (idx % 13)) : static_cast<char>(' ' + ((state >> 16U) % 90));
  }
  return text;
}

}  // namespace

// The decompressed message, given to onMessage, is compressed again by its echo: the compression must not write into
// the memory it reads (the decompression buffer used to be the compression buffer too).
TEST(WebSocketInputPayloadTest, CompressedEchoRoundTrips) {
  const auto params = NoContextTakeoverParams();
  WebSocketConfig config;
  config.deflateConfig.minCompressSize = 16;
  SharedDeflateStreams sharedStreams;
  EchoServer server(false, config);
  server.handler->enableCompression(params, &sharedStreams);
  DeflateContext client(params, DeflateConfig(), /*isServerSide=*/false);

  for (const std::size_t size :
       {std::size_t{300}, std::size_t{16384}, std::size_t{32768}, std::size_t{49152}, std::size_t{100000}}) {
    const std::string text = MakeMixedText(size);
    RawBytes compressed;
    ASSERT_EQ(client.compress(sv_bytes(text), compressed), nullptr);
    RawBytes input;
    BuildFrame(input, Opcode::Text, buf_bytes(compressed), true, true, kClientMask, /*rsv1=*/true);

    const auto result = server.handler->processInput(buf_bytes(input));
    EXPECT_EQ(result.bytesConsumed, input.size());
    EXPECT_FALSE(result.outputRefersToInput);
    const std::string output = WriteAllOutput(*server.handler);
    const auto frame = ParseFrame(sv_bytes(output), kNoLimit, /*isServerSide=*/false, /*allowRsv1=*/true);
    ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
    RawBytes echo;
    if (frame.header.rsv1) {
      ASSERT_EQ(client.decompress(frame.payload, echo), nullptr);
    } else {
      echo.append(frame.payload);
    }
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(echo.data()), echo.size()), text) << size;
  }
}

// A message sent uncompressed (no RSV1) on a connection that negotiated compression is delivered without going through
// the reassembly buffer, so its echo can be sent from the input (here, incompressible bytes sent as such).
TEST(WebSocketInputPayloadTest, UncompressedMessageWithCompressionNegotiated) {
  WebSocketConfig config;
  config.deflateConfig.minCompressSize = 16;
  EchoServer server(false, config);
  server.handler->enableCompression(NoContextTakeoverParams());

  std::string payload(20000, '\0');
  uint32_t rng = 7;
  for (char& ch : payload) {
    rng = (rng * 1103515245U) + 12345U;
    ch = static_cast<char>(rng >> 16U);
  }
  const RawBytes input = ClientFrame(Opcode::Binary, payload);

  EXPECT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);
  EXPECT_EQ(server.nbMessages, 1);
  EXPECT_EQ(WriteAllOutput(*server.handler), ServerFrameBytes(Opcode::Binary, payload));
}

// Handlers of the same event loop sharing their streams: interleaved compressed messages each way stay independent.
TEST(WebSocketInputPayloadTest, HandlersSharingDeflateStreams) {
  const auto params = NoContextTakeoverParams();
  WebSocketConfig config;
  config.deflateConfig.minCompressSize = 16;
  SharedDeflateStreams sharedStreams;
  EchoServer server1(false, config);
  EchoServer server2(false, config);
  server1.handler->enableCompression(params, &sharedStreams);
  server2.handler->enableCompression(params, &sharedStreams);
  DeflateContext client(params, DeflateConfig(), /*isServerSide=*/false);

  for (int round = 0; round < 3; ++round) {
    for (auto* server : {&server1, &server2}) {
      const std::string text = MakeEchoPayload(3000, static_cast<std::size_t>(round) + (server == &server1 ? 0 : 7));
      RawBytes compressed;
      ASSERT_EQ(client.compress(sv_bytes(text), compressed), nullptr);
      RawBytes input;
      BuildFrame(input, Opcode::Text, buf_bytes(compressed), true, true, kClientMask, /*rsv1=*/true);
      ASSERT_EQ(server->handler->processInput(buf_bytes(input)).bytesConsumed, input.size());

      const std::string output = WriteAllOutput(*server->handler);
      const auto frame = ParseFrame(sv_bytes(output), kNoLimit, /*isServerSide=*/false, /*allowRsv1=*/true);
      ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
      ASSERT_TRUE(frame.header.rsv1);
      RawBytes echo;
      ASSERT_EQ(client.decompress(frame.payload, echo), nullptr);
      EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(echo.data()), echo.size()), text);
    }
  }
}

namespace {

// Compressed text frame of a client, compressed by 'client'.
RawBytes CompressedClientFrame(DeflateContext& client, std::string_view text) {
  RawBytes compressed;
  EXPECT_EQ(client.compress(sv_bytes(text), compressed), nullptr);
  RawBytes frame;
  BuildFrame(frame, Opcode::Text, buf_bytes(compressed), true, true, kClientMask, /*rsv1=*/true);
  return frame;
}

struct ServerMessage {
  bool operator==(const ServerMessage&) const = default;

  Opcode opcode;
  std::string payload;
};

// The messages of the server frames making 'output', decompressed by 'client'.
vector<ServerMessage> ParseServerFrames(DeflateContext& client, std::string_view output) {
  vector<ServerMessage> messages;
  while (!output.empty()) {
    const auto frame = ParseFrame(sv_bytes(output), kNoLimit, /*isServerSide=*/false, /*allowRsv1=*/true);
    if (frame.status != FrameParseResult::Status::Complete) {
      ADD_FAILURE() << "incomplete frame";
      break;
    }
    RawBytes payload;
    if (frame.header.rsv1) {
      EXPECT_EQ(client.decompress(frame.payload, payload), nullptr);
    } else {
      payload.append(frame.payload);
    }
    messages.emplace_back(frame.header.opcode,
                          std::string(reinterpret_cast<const char*>(payload.data()), payload.size()));
    output.remove_prefix(frame.bytesConsumed);
  }
  return messages;
}

// Server echoing the messages it receives, compressed without context takeover, and the client of its connection.
struct CompressedEchoServer {
  static WebSocketConfig Config() {
    WebSocketConfig config;
    config.deflateConfig.minCompressSize = 16;
    return config;
  }

  CompressedEchoServer() { server.handler->enableCompression(NoContextTakeoverParams()); }

  EchoServer server{false, Config()};
  DeflateContext client{NoContextTakeoverParams(), DeflateConfig(), /*isServerSide=*/false};
};

}  // namespace

// A large compressed message is sent from the compression buffer, without being copied to the output buffer, and
// stays there once the input is released: it does not refer to the input.
TEST(WebSocketInputPayloadTest, LargeCompressedEchoIsSentFromTheCompressionBuffer) {
  CompressedEchoServer echo;
  const std::string text = MakeMixedText(100000);
  const RawBytes input = CompressedClientFrame(echo.client, text);

  const auto result = echo.server.handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_FALSE(result.outputRefersToInput);
  echo.server.handler->releaseInput();

  StringViewBuffer fragments;
  echo.server.handler->getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 2U);
  EXPECT_GE(fragments.data()[1].size(), 4096U);
  EXPECT_EQ(fragments.data()[0].size(), fragments.data()[1].size() > 0xFFFFU ? 10U : 4U);  // the frame header
  EXPECT_EQ(echo.server.handler->pendingOutputSize(), fragments.data()[0].size() + fragments.data()[1].size());

  EXPECT_EQ(ParseServerFrames(echo.client, WriteAllOutput(*echo.server.handler)),
            (vector<ServerMessage>{{Opcode::Text, text}}));
}

// The compressed payload still waiting for the socket when the next compressed message arrives is copied to the
// output buffer before the compression buffer receives the decompressed message.
TEST(WebSocketInputPayloadTest, PendingCompressedPayloadIsCopiedBeforeDecompression) {
  CompressedEchoServer echo;
  const std::string first = MakeMixedText(60000);
  const std::string second = MakeMixedText(50000) + "!";

  const RawBytes input1 = CompressedClientFrame(echo.client, first);
  ASSERT_FALSE(echo.server.handler->processInput(buf_bytes(input1)).outputRefersToInput);
  // The socket only takes the header and the start of the payload.
  StringViewBuffer fragments;
  echo.server.handler->getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 2U);
  std::string written(fragments.data()[0]);
  written.append(fragments.data()[1].substr(0, 1000));
  echo.server.handler->onOutputWritten(written.size());
  echo.server.handler->releaseInput();

  const RawBytes input2 = CompressedClientFrame(echo.client, second);
  EXPECT_EQ(echo.server.handler->processInput(buf_bytes(input2)).bytesConsumed, input2.size());
  written += WriteAllOutput(*echo.server.handler);
  EXPECT_EQ(ParseServerFrames(echo.client, written),
            (vector<ServerMessage>{{Opcode::Text, first}, {Opcode::Text, second}}));
}

TEST(WebSocketInputPayloadTest, FramesQueuedAfterACompressedPayloadKeepTheirOrder) {
  CompressedEchoServer echo;
  const std::string first = MakeMixedText(70000);
  const std::string second = MakeMixedText(30000);
  RawBytes input = CompressedClientFrame(echo.client, first);
  const RawBytes ping = ClientFrame(Opcode::Ping, "ping");
  const RawBytes last = CompressedClientFrame(echo.client, second);
  input.append(ping.data(), ping.size());
  input.append(last.data(), last.size());

  // The first echo is copied once the Pong is queued, the last one stays in the compression buffer.
  const auto result = echo.server.handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_FALSE(result.outputRefersToInput);
  EXPECT_EQ(echo.server.nbMessages, 2);
  StringViewBuffer fragments;
  echo.server.handler->getPendingOutputFragments(fragments);
  EXPECT_EQ(fragments.size(), 2U);
  EXPECT_EQ(ParseServerFrames(echo.client, WriteAllOutput(*echo.server.handler)),
            (vector<ServerMessage>{{Opcode::Text, first}, {Opcode::Pong, "ping"}, {Opcode::Text, second}}));
}

// On the client side, a large compressed message is masked in place in the compression buffer, and sent from there.
TEST(WebSocketInputPayloadTest, ClientSideLargeCompressedMessageIsMaskedInPlace) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.deflateConfig.minCompressSize = 16;
  WebSocketHandler client(config, WebSocketCallbacks(), NoContextTakeoverParams());
  const std::string text = MakeMixedText(80000);
  ASSERT_TRUE(client.sendText(text));
  StringViewBuffer fragments;
  client.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 2U);

  const std::string output = WriteAllOutput(client);
  const auto frame = ParseFrame(sv_bytes(output), kNoLimit, /*isServerSide=*/true, /*allowRsv1=*/true);
  ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_EQ(frame.bytesConsumed, output.size());
  EXPECT_TRUE(frame.header.masked);
  EXPECT_TRUE(frame.header.rsv1);
  RawBytes payload(frame.payload.data(), frame.payload.size());
  ApplyMask(std::span<std::byte>(payload.data(), payload.size()), frame.header.maskingKey);
  DeflateContext server(NoContextTakeoverParams(), DeflateConfig(), /*isServerSide=*/true);
  RawBytes message;
  ASSERT_EQ(server.decompress(buf_bytes(payload), message), nullptr);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(message.data()), message.size()), text);
}

#endif  // AERONET_ENABLE_ZLIB

// ============================================================================
// End of the connection: input ignored after it, reported once
// ============================================================================

struct WebSocketHandlerTestAccess {
  static std::size_t MessageBufferCapacity(const WebSocketHandler& handler) {
    return handler._message.buffer.capacity();
  }
  static std::size_t OutputBufferCapacity(const WebSocketHandler& handler) { return handler._outputBuffer.capacity(); }
#ifdef AERONET_ENABLE_ZLIB
  static std::size_t CompressBufferCapacity(const WebSocketHandler& handler) {
    return handler._compressBuffer.capacity();
  }
#endif
};

namespace {

// The largest capacity a buffer of the received messages keeps between messages (see websocket-handler.cpp).
constexpr std::size_t kMaxRetainedBufferCapacity = 64UL * 1024UL;

RawBytes Concat(std::initializer_list<RawBytes> frames) {
  RawBytes all;
  for (const RawBytes& frame : frames) {
    all.append(frame.data(), frame.size());
  }
  return all;
}

}  // namespace

// After the Close frame of the server, a client handler answers it and processes nothing more: neither a message nor a
// second Close frame following it in the same input, nor any later input.
TEST_F(WebSocketHandlerTest, ClientSideIgnoresFramesAfterTheCloseFrame) {
  RawBytes close1;
  BuildCloseFrame(close1, CloseCode::Normal, "bye");
  RawBytes close2;
  BuildCloseFrame(close2, CloseCode::GoingAway, "again");
  const RawBytes input = Concat({close1, BuildUnmaskedFrame(Opcode::Text, "after close"), close2});

  const auto result = handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::ResponseReady);
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(lastCloseCode, CloseCode::Normal);
  EXPECT_EQ(lastCloseReason, "bye");
  EXPECT_EQ(messageCount, 0);
  EXPECT_TRUE(handler->isCloseComplete());
  // Only the answer to the first Close frame.
  const std::string output = WriteAllOutput(*handler);
  const auto frame = ParseFrame(sv_bytes(output), kNoLimit, /*isServerSide=*/true, false);
  ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
  EXPECT_EQ(frame.bytesConsumed, output.size());
  EXPECT_EQ(frame.header.opcode, Opcode::Close);

  const RawBytes ping = BuildUnmaskedFrame(Opcode::Ping, "ping");
  const auto later = handler->processInput(buf_bytes(ping));
  EXPECT_EQ(later.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(later.bytesConsumed, ping.size());
  EXPECT_EQ(pingCount, 0);
  EXPECT_FALSE(handler->hasPendingOutput());
}

// A failed connection processes nothing more of the peer (RFC 6455 §7.1.7): onError is its only callback.
TEST_F(WebSocketHandlerTest, FailedConnectionIgnoresTheRestOfTheInput) {
  RawBytes invalid = BuildUnmaskedFrame(Opcode::Text, "rsv2");
  invalid[0] |= kRsv2Bit;
  RawBytes close;
  BuildCloseFrame(close, CloseCode::Normal);
  const RawBytes input = Concat({invalid, BuildUnmaskedFrame(Opcode::Text, "ignored"), close});

  const auto result = handler->processInput(buf_bytes(input));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(result.bytesConsumed, input.size());
  EXPECT_EQ(errorCount, 1);
  EXPECT_EQ(lastErrorCode, CloseCode::ProtocolError);
  EXPECT_EQ(messageCount, 0);
  EXPECT_EQ(closeCount, 0);

  const RawBytes text = BuildUnmaskedFrame(Opcode::Text, "later");
  EXPECT_EQ(handler->processInput(buf_bytes(text)).bytesConsumed, text.size());
  EXPECT_EQ(messageCount, 0);
  EXPECT_EQ(errorCount, 1);

  // The transport closing does not report the end again.
  handler->onTransportClosing();
  EXPECT_EQ(closeCount, 0);
}

// A connection closing without closing handshake gets onClose with AbnormalClosure, once, and can send nothing more.
TEST_F(WebSocketHandlerTest, TransportClosingReportsAbnormalClosure) {
  int nbCalls = 0;
  CloseCode code{CloseCode::Normal};
  bool reasonEmpty = true;
  bool sent = true;
  WebSocketCallbacks callbacks;
  callbacks.onClose = [&, pHandler = handler.get()](CloseCode closeCode, std::string_view reason) {
    ++nbCalls;
    code = closeCode;
    reasonEmpty = reason.empty();
    sent = pHandler->sendText("too late") || pHandler->sendClose();
  };
  handler->setCallbacks(std::move(callbacks));

  handler->onTransportClosing();
  EXPECT_EQ(nbCalls, 1);
  EXPECT_EQ(code, CloseCode::AbnormalClosure);
  EXPECT_FALSE(reasonEmpty);
  EXPECT_FALSE(sent);
  EXPECT_FALSE(handler->hasPendingOutput());

  handler->onTransportClosing();
  EXPECT_EQ(nbCalls, 1);
}

// Our Close frame left unanswered: the closing handshake did not complete.
TEST_F(WebSocketHandlerTest, TransportClosingAfterUnansweredCloseReportsAbnormalClosure) {
  ASSERT_TRUE(handler->sendClose(CloseCode::GoingAway));
  handler->onTransportClosing();
  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(lastCloseCode, CloseCode::AbnormalClosure);
}

// After the closing handshake, onClose reported the Close frame of the peer: the transport closing adds nothing.
TEST_F(WebSocketHandlerTest, TransportClosingAfterClosingHandshakeReportsNothing) {
  RawBytes close;
  BuildCloseFrame(close, CloseCode::Normal, "done");
  (void)process(close);
  ASSERT_EQ(closeCount, 1);
  handler->onTransportClosing();
  EXPECT_EQ(closeCount, 1);
  EXPECT_EQ(lastCloseCode, CloseCode::Normal);
}

// ============================================================================
// A callback throwing while the input is processed
// ============================================================================

// What the server does when processInput() throws (internal::ProtocolDispatch::closeAfterInputProcessingException()):
// the frames already queued, a large echo sent from the input included, are followed by a Close frame with
// InternalError, the rest of the input is ignored, and the end of the connection is reported once its transport closes.
TEST(WebSocketInputProcessingExceptionTest, FailsTheConnectionWithInternalError) {
  auto server = std::make_unique<WebSocketHandler>(WebSocketConfig());
  int nbMessages = 0;
  int nbClose = 0;
  CloseCode closeCode{CloseCode::Normal};
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [&nbMessages, pServer = server.get()](std::span<const std::byte> payload, bool isBinary) {
    ++nbMessages;
    if (!isBinary) {
      throw std::runtime_error("callback failure");
    }
    pServer->sendBinary(payload);
  };
  callbacks.onClose = [&nbClose, &closeCode](CloseCode code, std::string_view /*reason*/) {
    ++nbClose;
    closeCode = code;
  };
  server->setCallbacks(std::move(callbacks));

  const std::string payload = MakeEchoPayload(8192);
  RawBytes input = ClientFrame(Opcode::Binary, payload);
  const RawBytes throwing = ClientFrame(Opcode::Text, "throw");
  input.append(throwing.data(), throwing.size());
  EXPECT_THROW(static_cast<void>(server->processInput(buf_bytes(input))), std::runtime_error);

  server->onInputProcessingException();
  server->releaseInput();
  std::ranges::fill(input, std::byte{0});  // the input buffer is cleared
  RawBytes closeFrame;
  BuildCloseFrame(closeFrame, CloseCode::InternalError);
  EXPECT_EQ(WriteAllOutput(*server),
            ServerFrameBytes(Opcode::Binary, payload) +
                std::string(reinterpret_cast<const char*>(closeFrame.data()), closeFrame.size()));

  const RawBytes later = ClientFrame(Opcode::Binary, "later");
  EXPECT_EQ(server->processInput(buf_bytes(later)).bytesConsumed, later.size());
  EXPECT_EQ(nbMessages, 2);
  EXPECT_FALSE(server->hasPendingOutput());

  EXPECT_EQ(nbClose, 0);
  server->onTransportClosing();
  EXPECT_EQ(nbClose, 1);
  EXPECT_EQ(closeCode, CloseCode::AbnormalClosure);
  server->onTransportClosing();
  EXPECT_EQ(nbClose, 1);
}

// onClose throwing after the Close frame of the peer: the closing handshake is complete, its end already reported.
TEST(WebSocketInputProcessingExceptionTest, AfterTheClosingHandshakeNothingMoreIsSentNorReported) {
  int nbClose = 0;
  WebSocketCallbacks callbacks;
  callbacks.onClose = [&nbClose](CloseCode /*code*/, std::string_view /*reason*/) {
    ++nbClose;
    throw std::runtime_error("onClose failure");
  };
  WebSocketHandler server(WebSocketConfig(), std::move(callbacks));
  RawBytes close;
  BuildCloseFrame(close, CloseCode::Normal, "bye", true, kClientMask);
  EXPECT_THROW(static_cast<void>(server.processInput(buf_bytes(close))), std::runtime_error);

  server.onInputProcessingException();
  RawBytes answer;
  BuildCloseFrame(answer, CloseCode::Normal, "bye");
  EXPECT_EQ(WriteAllOutput(server), std::string(reinterpret_cast<const char*>(answer.data()), answer.size()));
  server.onTransportClosing();
  EXPECT_EQ(nbClose, 1);
}

// ============================================================================
// Memory of the received messages
// ============================================================================

// A large fragmented message does not leave its reassembly buffer allocated, a small one keeps it for the next one.
TEST_F(WebSocketHandlerTest, LargeFragmentedMessageBufferIsReleased) {
  const std::string fragment = MakeEchoPayload(256UL * 1024UL);
  (void)process(BuildUnmaskedFrame(Opcode::Binary, fragment, false));
  (void)process(BuildUnmaskedFrame(Opcode::Continuation, fragment, false));
  EXPECT_GT(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), kMaxRetainedBufferCapacity);
  (void)process(BuildUnmaskedFrame(Opcode::Continuation, fragment, true));
  ASSERT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, fragment + fragment + fragment);
  EXPECT_EQ(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), 0U);

  (void)process(BuildUnmaskedFrame(Opcode::Text, "small ", false));
  (void)process(BuildUnmaskedFrame(Opcode::Continuation, "message", true));
  EXPECT_EQ(lastMessage, "small message");
  EXPECT_GT(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), 0U);
  EXPECT_LE(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), kMaxRetainedBufferCapacity);
}

TEST_F(WebSocketHandlerTest, OversizedMessageBufferIsReleasedWhenTheConnectionFails) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 300UL * 1024UL;
  handler = makeRecordingHandler(config);
  const std::string fragment = MakeEchoPayload(200UL * 1024UL);
  (void)process(BuildUnmaskedFrame(Opcode::Binary, fragment, false));
  EXPECT_GT(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), kMaxRetainedBufferCapacity);
  EXPECT_EQ(process(BuildUnmaskedFrame(Opcode::Continuation, fragment, true)).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_EQ(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), 0U);
}

// A peer reading a bit slower than the frames are queued (a client pacing its sends on bufferedAmount()) leaves some
// output pending at all times: the output buffer drops its written bytes instead of holding everything sent.
TEST(WebSocketOutputBufferTest, WrittenBytesAreErasedWhileOutputStaysPending) {
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketHandler handler(config);
  const std::string payload = MakeEchoPayload(1000);
  const std::string frame = ServerFrameBytes(Opcode::Binary, payload);
  constexpr std::size_t kNbMessages = 2000;
  constexpr std::size_t kPendingBytes = 100;
  std::string written;
  StringViewBuffer fragments;
  for (std::size_t msgPos = 0; msgPos < kNbMessages; ++msgPos) {
    ASSERT_TRUE(handler.sendBinary(sv_bytes(payload)));
    handler.getPendingOutputFragments(fragments);
    ASSERT_EQ(fragments.size(), 1U);
    const std::string_view pending = fragments.data()[0];
    written.append(pending.substr(0, pending.size() - kPendingBytes));
    handler.onOutputWritten(pending.size() - kPendingBytes);
    ASSERT_EQ(handler.pendingOutputSize(), kPendingBytes);
  }
  EXPECT_LE(WebSocketHandlerTestAccess::OutputBufferCapacity(handler), kMaxRetainedBufferCapacity);

  written += WriteAllOutput(handler);
  std::string expected;
  for (std::size_t msgPos = 0; msgPos < kNbMessages; ++msgPos) {
    expected += frame;
  }
  ASSERT_EQ(written.size(), expected.size());
  EXPECT_TRUE(written == expected);
}

// The written bytes are erased before the unsent part of an echo is copied from the input: the output keeps its order.
TEST(WebSocketOutputBufferTest, WrittenBytesAreErasedBeforeTheInputPayloadIsCopied) {
  EchoServer server;
  const std::string first = MakeEchoPayload(20000, 1);
  const std::string second = MakeEchoPayload(64UL * 1024UL, 2);
  ASSERT_TRUE(server.handler->sendBinary(sv_bytes(first)));
  const RawBytes input = ClientFrame(Opcode::Binary, second);
  ASSERT_TRUE(server.handler->processInput(buf_bytes(input)).outputRefersToInput);

  // Most of the first frame is written, then the echo is copied from the input, which may then be reused.
  constexpr std::size_t kWrittenBytes = 18000;
  server.handler->onOutputWritten(kWrittenBytes);
  server.handler->releaseInput();

  EXPECT_EQ(WriteAllOutput(*server.handler),
            ServerFrameBytes(Opcode::Binary, first).substr(kWrittenBytes) + ServerFrameBytes(Opcode::Binary, second));
}

// The output buffer keeps the capacity of a series of large messages, and the smaller outputs after them give it back.
TEST(WebSocketOutputBufferTest, LargeMessageCapacityIsHalvedByTheSmallerOutputsAfterIt) {
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketHandler handler(config);
  const std::string large = MakeEchoPayload(1UL << 20U);
  ASSERT_TRUE(handler.sendBinary(sv_bytes(large)));
  EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Binary, large));
  const std::size_t largeCapacity = WebSocketHandlerTestAccess::OutputBufferCapacity(handler);
  ASSERT_GT(largeCapacity, 8 * kMaxRetainedBufferCapacity);

  ASSERT_TRUE(handler.sendBinary(sv_bytes(large)));
  EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Binary, large));
  EXPECT_EQ(WebSocketHandlerTestAccess::OutputBufferCapacity(handler), largeCapacity);

  ASSERT_TRUE(handler.sendPing());
  EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Ping, ""));
  EXPECT_EQ(WebSocketHandlerTestAccess::OutputBufferCapacity(handler), largeCapacity / 2);

  for (int pingPos = 0; pingPos < 8; ++pingPos) {
    ASSERT_TRUE(handler.sendPing());
    EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Ping, ""));
  }
  EXPECT_GT(WebSocketHandlerTestAccess::OutputBufferCapacity(handler), kMaxRetainedBufferCapacity / 2);
  EXPECT_LE(WebSocketHandlerTestAccess::OutputBufferCapacity(handler), kMaxRetainedBufferCapacity);
}

#ifdef AERONET_ENABLE_ZLIB

// So does the compression buffer, once the compressed message sent from it is entirely written.
TEST(WebSocketOutputBufferTest, CompressedMessageCapacityIsHalvedByTheSmallerOutputsAfterIt) {
  WebSocketConfig config;
  config.isServerSide = true;
  WebSocketHandler handler(config, WebSocketCallbacks(), NoContextTakeoverParams());
  DeflateContext client(NoContextTakeoverParams(), DeflateConfig(), /*isServerSide=*/false);
  const std::string text = MakeMixedText(1UL << 20U);
  for (int msgPos = 0; msgPos < 2; ++msgPos) {
    ASSERT_TRUE(handler.sendText(text));
    // The socket takes the frame header and a part of the payload first.
    StringViewBuffer fragments;
    handler.getPendingOutputFragments(fragments);
    ASSERT_EQ(fragments.size(), 2U);
    std::string written(fragments.data()[0]);
    written.append(fragments.data()[1].substr(0, 1000));
    handler.onOutputWritten(written.size());
    EXPECT_GT(WebSocketHandlerTestAccess::CompressBufferCapacity(handler), 4 * kMaxRetainedBufferCapacity);

    written += WriteAllOutput(handler);
    EXPECT_EQ(ParseServerFrames(client, written), (vector<ServerMessage>{{Opcode::Text, text}}));

    for (int pingPos = 0; pingPos < 8; ++pingPos) {
      ASSERT_TRUE(handler.sendPing());
      EXPECT_EQ(WriteAllOutput(handler), ServerFrameBytes(Opcode::Ping, ""));
    }
    EXPECT_LE(WebSocketHandlerTestAccess::CompressBufferCapacity(handler), kMaxRetainedBufferCapacity);
  }
}

#endif

#ifdef AERONET_ENABLE_ZLIB

namespace {

// A compressed frame of a server (unmasked) holding 'message', compressed by 'server'.
RawBytes CompressedServerFrame(DeflateContext& server, Opcode opcode, std::string_view message) {
  RawBytes compressed;
  EXPECT_EQ(server.compress(sv_bytes(message), compressed), nullptr);
  RawBytes frame;
  BuildFrame(frame, opcode, buf_bytes(compressed), true, false, MaskingKey{}, true);
  return frame;
}

constexpr DeflateNegotiatedParams kContextTakeoverParams{
    .serverMaxWindowBits = 15,
    .clientMaxWindowBits = 15,
    .serverNoContextTakeover = false,
    .clientNoContextTakeover = false,
};

}  // namespace

// A compression bomb (a few kilobytes inflating to megabytes) leaves neither its decompressed message nor its
// compressed data allocated.
TEST_F(WebSocketHandlerTest, DecompressedMessageBuffersAreReleased) {
  WebSocketConfig config;
  config.isServerSide = false;
  handler = makeRecordingHandler(config, kContextTakeoverParams);
  DeflateContext server(kContextTakeoverParams, DeflateConfig(), /*isServerSide=*/true);
  const std::string bomb(8UL << 20U, 'a');
  const RawBytes frame = CompressedServerFrame(server, Opcode::Binary, bomb);
  EXPECT_LT(frame.size(), 16UL * 1024UL);

  EXPECT_EQ(process(frame).action, ProtocolProcessResult::Action::Continue);
  ASSERT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage.size(), bomb.size());
  EXPECT_LE(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), kMaxRetainedBufferCapacity);
  EXPECT_LE(WebSocketHandlerTestAccess::CompressBufferCapacity(*handler), kMaxRetainedBufferCapacity);

  // The stream of the connection goes on (context takeover).
  (void)process(CompressedServerFrame(server, Opcode::Text, "next message"));
  EXPECT_EQ(messageCount, 2);
  EXPECT_EQ(lastMessage, "next message");
}

TEST_F(WebSocketHandlerTest, DecompressedMessageBufferIsReleasedWhenTooLarge) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1UL << 20U;
  handler = makeRecordingHandler(config, kContextTakeoverParams);
  DeflateContext server(kContextTakeoverParams, DeflateConfig(), /*isServerSide=*/true);

  EXPECT_EQ(process(CompressedServerFrame(server, Opcode::Binary, std::string(4UL << 20U, 'a'))).action,
            ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_LE(WebSocketHandlerTestAccess::MessageBufferCapacity(*handler), kMaxRetainedBufferCapacity);
  EXPECT_LE(WebSocketHandlerTestAccess::CompressBufferCapacity(*handler), kMaxRetainedBufferCapacity);
}

// ============================================================================
// A message that does not shrink, with and without context takeover
// ============================================================================

namespace {

struct DirectionAndTakeover {
  bool serverSends;
  bool contextTakeover;
};

class WebSocketIncompressibleMessageTest : public ::testing::TestWithParam<DirectionAndTakeover> {};

std::string AsString(std::span<const std::byte> payload) {
  return {reinterpret_cast<const char*>(payload.data()), payload.size()};
}

std::string RandomBytes(std::size_t size) {
  std::mt19937 rng(7);  // NOLINT(bugprone-random-generator-seed) the same bytes on each run
  std::string bytes(size, '\0');
  for (char& byte : bytes) {
    byte = static_cast<char>(rng());
  }
  return bytes;
}

}  // namespace

// With context takeover, a message that compression does not shrink is still sent compressed: it went through the
// compression stream, and the next messages may refer to it, so the stream of the peer must hold it too. Sent
// uncompressed, the next message referring to it fails to decompress (1007), or decompresses to wrong bytes. Without
// context takeover, nothing refers to it: it is sent uncompressed.
TEST_P(WebSocketIncompressibleMessageTest, PeerDecompressesTheNextMessages) {
  const auto [serverSends, contextTakeover] = GetParam();
  const DeflateNegotiatedParams params{
      .serverMaxWindowBits = 15,
      .clientMaxWindowBits = 15,
      .serverNoContextTakeover = !contextTakeover,
      .clientNoContextTakeover = !contextTakeover,
  };
  WebSocketConfig senderConfig;
  senderConfig.isServerSide = serverSends;
  WebSocketConfig receiverConfig;
  receiverConfig.isServerSide = !serverSends;
  WebSocketHandler sender(senderConfig, WebSocketCallbacks(), params);
  vector<std::string> received;
  WebSocketCallbacks callbacks;
  callbacks.onMessage = [&received](std::span<const std::byte> payload, bool /*isBinary*/) {
    received.emplace_back(AsString(payload));
  };
  callbacks.onError = [](CloseCode code, std::string_view message) {
    ADD_FAILURE() << "connection failed with " << static_cast<int>(code) << ": " << message;
  };
  WebSocketHandler receiver(receiverConfig, std::move(callbacks), params);

  // JSON updates above minCompressSize, referring to each other, and a binary blob that does not compress between them.
  const auto update = [](int price) {
    return R"({"channel":"ticker","type":"update","data":[{"symbol":"BTC/USD","bid":)" + std::to_string(price) +
           R"(,"bid_qty":0.5,"ask":97001.2,"ask_qty":1.25,"last":97000.5,"volume":1234.5,"vwap":96999.9,"low":95000.0,)"
           R"("high":98000.0,"change":12.5,"change_pct":0.01,"timestamp":"2026-11-23T10:00:00.000000Z"}]})";
  };
  const vector<std::string> messages{update(97000), update(97001), RandomBytes(600), update(97002), update(97003)};
  std::string wire;
  for (const std::string& message : messages) {
    ASSERT_TRUE(sender.sendBinary(sv_bytes(message)));
    const std::string frameBytes = WriteAllOutput(sender);
    const auto frame = ParseFrame(sv_bytes(frameBytes), kNoLimit, !serverSends, /*allowRsv1=*/true);
    ASSERT_EQ(frame.status, FrameParseResult::Status::Complete);
    if (message.size() == 600) {
      EXPECT_EQ(frame.header.rsv1, contextTakeover);
    } else {
      EXPECT_TRUE(frame.header.rsv1);
    }
    wire += frameBytes;
  }

  const auto result = receiver.processInput(sv_bytes(wire));
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, wire.size());
  EXPECT_EQ(received, messages);
}

// maxMessageSize limits the decompressed message: one of exactly this size is received even if its compressed data is
// larger, in one frame or in fragments.
TEST_F(WebSocketHandlerTest, IncompressibleMessageOfMaxMessageSize) {
  for (const std::size_t maxMessageSize : {std::size_t{16}, std::size_t{4097}, std::size_t{1} << 20U}) {
    // Random bytes whose fixed Huffman codes are of 9 bits (RFC 1951 §3.2.6), the worst case of a compressor using
    // them.
    std::string message = RandomBytes(maxMessageSize);
    for (char& byte : message) {
      byte = static_cast<char>(144 + (static_cast<unsigned char>(byte) % 112));
    }
    for (const int8_t level : {int8_t{0}, int8_t{1}, int8_t{6}}) {
      DeflateContext peer(kContextTakeoverParams, DeflateConfig{.compressionLevel = level}, /*isServerSide=*/true);
      RawBytes compressed;
      ASSERT_EQ(peer.compress(sv_bytes(message), compressed), nullptr);
      WebSocketConfig config;
      config.isServerSide = false;
      config.maxMessageSize = maxMessageSize;
      for (const std::size_t firstFragmentSize : {std::size_t{0}, static_cast<std::size_t>(compressed.size() / 2U)}) {
        handler = makeRecordingHandler(config, kContextTakeoverParams);
        RawBytes frames;
        const auto payload = buf_bytes(compressed);
        if (firstFragmentSize != 0) {
          BuildFrame(frames, Opcode::Binary, payload.first(firstFragmentSize), false, false, MaskingKey{}, true);
        }
        BuildFrame(frames, firstFragmentSize == 0 ? Opcode::Binary : Opcode::Continuation,
                   payload.subspan(firstFragmentSize), true, false, MaskingKey{}, firstFragmentSize == 0);
        messageCount = 0;
        EXPECT_EQ(process(frames).action, ProtocolProcessResult::Action::Continue)
            << lastErrorMessage << ", " << maxMessageSize << " bytes compressed to " << compressed.size();
        EXPECT_EQ(messageCount, 1);
        EXPECT_EQ(lastMessage, message);
      }
    }
  }
}

// Compressed data larger than what a message of maxMessageSize bytes may give is not buffered.
TEST_F(WebSocketHandlerTest, CompressedDataBeyondMaxMessageSizeFails) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1000;
  handler = makeRecordingHandler(config, kContextTakeoverParams);
  // Empty stored blocks, then the header of the one removed by the sender (RFC 7692 §7.2.1): an empty message.
  std::string emptyBlocks;
  while (emptyBlocks.size() < 1300U) {
    emptyBlocks.append("\x00\x00\x00\xFF\xFF", 5);
  }
  emptyBlocks.push_back('\0');
  RawBytes frame;
  BuildFrame(frame, Opcode::Binary, sv_bytes(emptyBlocks), false, false, MaskingKey{}, true);
  EXPECT_EQ(process(frame).action, ProtocolProcessResult::Action::Close);
  EXPECT_EQ(lastErrorCode, CloseCode::MessageTooBig);
  EXPECT_EQ(messageCount, 0);

  // Unlimited, the bound does not overflow.
  config.maxMessageSize = kNoLimit;
  handler = makeRecordingHandler(config, kContextTakeoverParams);
  frame.clear();
  BuildFrame(frame, Opcode::Binary, sv_bytes(emptyBlocks), true, false, MaskingKey{}, true);
  EXPECT_EQ(process(frame).action, ProtocolProcessResult::Action::Continue);
  EXPECT_EQ(messageCount, 1);
  EXPECT_EQ(lastMessage, "");
}

// The compressed data of a message may exceed maxMessageSize by what deflate adds to incompressible data: a frame
// announcing more fails at its header, an uncompressed frame announcing more than maxMessageSize too.
TEST_F(WebSocketHandlerTest, CompressedFrameBeyondItsMessageFailsAtItsHeader) {
  WebSocketConfig config;
  config.isServerSide = false;
  config.maxMessageSize = 1000;
  // 1000 + 1000 / 8 + 1000 / 256 + 64 (see IncompressibleMessageOfMaxMessageSize)
  constexpr std::size_t kMaxCompressedSize = 1192;
  struct Case {
    bool rsv1;
    std::size_t payloadSize;
    bool fails;
  };
  for (const Case testCase :
       {Case{true, kMaxCompressedSize, false}, Case{true, kMaxCompressedSize + 1U, true}, Case{false, 1001, true}}) {
    SCOPED_TRACE(::testing::Message() << testCase.rsv1 << ' ' << testCase.payloadSize);
    handler = makeRecordingHandler(config, kContextTakeoverParams);
    pendingInput.clear();
    errorCount = 0;
    const RawBytes header = HeaderOfFrame(Opcode::Binary, testCase.payloadSize, false, testCase.rsv1);
    if (testCase.fails) {
      expectFailure(process(header), header, CloseCode::MessageTooBig, "Message too large");
    } else {
      expectIncompleteFrame(process(header));
    }
  }

  // A continuation frame of a compressed message: the rest of the bound of the compressed data.
  const std::string first(1000, 'c');  // not decompressed before the last fragment
  for (const std::size_t continuationSize :
       {kMaxCompressedSize - first.size(), kMaxCompressedSize - first.size() + 1U}) {
    SCOPED_TRACE(continuationSize);
    handler = makeRecordingHandler(config, kContextTakeoverParams);
    pendingInput.clear();
    errorCount = 0;
    RawBytes frame;
    BuildFrame(frame, Opcode::Binary, sv_bytes(first), false, false, MaskingKey{}, true);
    EXPECT_EQ(process(frame).action, ProtocolProcessResult::Action::Continue);
    const RawBytes header = HeaderOfFrame(Opcode::Continuation, continuationSize);
    if (continuationSize > kMaxCompressedSize - first.size()) {
      expectFailure(process(header), header, CloseCode::MessageTooBig, "Message too large");
    } else {
      expectIncompleteFrame(process(header));
    }
  }
}

INSTANTIATE_TEST_SUITE_P(DirectionsAndTakeover, WebSocketIncompressibleMessageTest,
                         ::testing::Values(DirectionAndTakeover{true, true}, DirectionAndTakeover{false, true},
                                           DirectionAndTakeover{true, false}, DirectionAndTakeover{false, false}),
                         [](const ::testing::TestParamInfo<DirectionAndTakeover>& info) {
                           return std::string(info.param.serverSends ? "ServerSends" : "ClientSends") +
                                  (info.param.contextTakeover ? "ContextTakeover" : "NoContextTakeover");
                         });

#endif  // AERONET_ENABLE_ZLIB

}  // namespace aeronet::websocket
