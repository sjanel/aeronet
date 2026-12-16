#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-handler.hpp"
#include "websocket-fuzz-content.hpp"
#include "websocket-fuzz-reference.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/websocket-compress.hpp"
#include "aeronet/websocket-deflate.hpp"
#endif

namespace aeronet::websocket::fuzz {
namespace {

constexpr std::size_t kNoLimit = std::numeric_limits<std::size_t>::max();

// ---- The steps of a connection: what the peer sends, and what the application and the transport of the handler do

// A message of the peer, in fragments of at most 'fragmentSizes' bytes (the rest in a last one).
struct MessageStep {
  bool binary;
  bool compressed;  // if permessage-deflate is negotiated
  std::vector<Chunk> chunks;
  std::vector<uint16_t> fragmentSizes;
  bool pingBetweenFragments;
};

// A single frame of the peer, allowed or not.
struct FrameStep {
  uint8_t opcode;
  bool fin;
  bool rsv1;
  std::string payload;
};

struct CloseStep {
  uint16_t code;
  std::string reason;
};

// Bytes of the peer that are not a frame, or a part of one only.
struct RawStep {
  std::string bytes;
};

enum class LocalAction : uint8_t {
  SendText,
  SendBinary,
  SendPing,
  SendPong,
  SendClose,      // with the code 'value'
  Write,          // write 'value' bytes of the pending output
  Drain,          // drainOutputBuffer()
  SweepDraining,  // onSweep() of a server being drained
  CheckTimeouts,  // checkTimeouts(), 'value' ms later
};

constexpr uint8_t kNbLocalActions = 9;

struct LocalStep {
  uint8_t action;
  uint16_t value;
  std::vector<Chunk> chunks;
};

using Step = std::variant<MessageStep, FrameStep, CloseStep, RawStep, LocalStep>;

struct HandlerSetup {
  bool isServerSide;
  bool echo;  // onMessage sends each message back
  uint32_t maxMessageSize;
  uint32_t maxFrameSize;
  uint32_t writtenInInput;  // the bytes written before the input is released, when the output refers to it
  MaskingKey maskingKey;
  // permessage-deflate
  bool deflate;
  bool sharedStreams;
  uint8_t serverMaxWindowBits;
  uint8_t clientMaxWindowBits;
  bool serverNoContextTakeover;
  bool clientNoContextTakeover;
  uint32_t minCompressSize;
};

constexpr std::chrono::milliseconds kIdleTimeout{60000};
// Never elapses on the clock of the test: the handler starts it on the real clock.
constexpr std::chrono::milliseconds kCloseTimeout = std::chrono::hours(24 * 365);

// The messages making the callback of the application do something else than an echo.
constexpr std::string_view kThrowMessage = "throw";
constexpr std::string_view kCloseMessage = "close";

#ifdef AERONET_ENABLE_ZLIB
DeflateNegotiatedParams MakeDeflateParams(const HandlerSetup& setup) {
  DeflateNegotiatedParams params;
  if (setup.deflate) {
    params.serverMaxWindowBits = setup.serverMaxWindowBits;
    params.clientMaxWindowBits = setup.clientMaxWindowBits;
    params.serverNoContextTakeover = setup.serverNoContextTakeover;
    params.clientNoContextTakeover = setup.clientNoContextTakeover;
  }
  return params;
}
#endif

WebSocketConfig MakeConfig(const HandlerSetup& setup) {
  WebSocketConfig config;
  config.isServerSide = setup.isServerSide;
  config.maxMessageSize = setup.maxMessageSize;
  config.maxFrameSize = setup.maxFrameSize;
  config.idleTimeout = kIdleTimeout;
  config.closeTimeout = kCloseTimeout;
#ifdef AERONET_ENABLE_ZLIB
  config.deflateConfig.enabled = setup.deflate;
  config.deflateConfig.minCompressSize = setup.minCompressSize;
#endif
  return config;
}

// One direction of the compression, as the peer sees it.
struct PeerDirection {
  explicit PeerDirection([[maybe_unused]] const HandlerSetup& setup, [[maybe_unused]] bool fromServer)
#ifdef AERONET_ENABLE_ZLIB
      : windowBits(fromServer ? setup.serverMaxWindowBits : setup.clientMaxWindowBits),
        noContextTakeover(fromServer ? setup.serverNoContextTakeover : setup.clientNoContextTakeover),
        compressor(6, std::max<uint8_t>(windowBits, 9)),
        decompressor(windowBits)
#endif
  {
  }

#ifdef AERONET_ENABLE_ZLIB
  uint8_t windowBits;
  bool noContextTakeover;
  WebSocketCompressor compressor;
  WebSocketDecompressor decompressor;
#endif
};

std::string Entry(std::string_view name, std::string_view payload) {
  return std::string(name).append(" ").append(payload);
}

std::string CloseEntry(std::string_view name, uint16_t code, std::string_view reason = {}) {
  return std::string(name).append(" ").append(std::to_string(code)).append(" ").append(reason);
}

// What an endpoint reported to its application, and the frames it sent, in order.
struct Transcript {
  std::vector<std::string> events;
  std::vector<std::string> sent;
};

// ---- The reference: an endpoint as RFC 6455 and RFC 7692 describe it, without any concern for copies

class ReferenceEndpoint {
 public:
  explicit ReferenceEndpoint(const HandlerSetup& setup)
      : _setup(setup), _deflate(setup, !setup.isServerSide), _allowRsv1(HasDeflate(setup)) {}

  static bool HasDeflate([[maybe_unused]] const HandlerSetup& setup) {
#ifdef AERONET_ENABLE_ZLIB
    return setup.deflate;
#else
    return false;
#endif
  }

  void receive(std::string_view bytes) {
    _input.append(bytes);
    while (!_ended) {
      const ReferenceFrame frame = ReferenceParseFrame(_input, _setup.maxFrameSize, _setup.isServerSide, _allowRsv1);
      if (frame.status == FrameParseResult::Status::Incomplete) {
        // A data frame that its message cannot hold fails as soon as its length is read, with the error it would get
        // once received.
        if (frame.lengthRead && frame.opcode < 8U && frame.payloadLength > messageRoom(frame)) {
          fail(isOutOfSequence(frame) ? 1002 : 1009);
          break;
        }
        return;
      }
      if (frame.status != FrameParseResult::Status::Complete) {
        fail(frame.status == FrameParseResult::Status::ProtocolError ? 1002 : 1009);
        break;
      }
      _input.erase(0, frame.size);
      onFrame(frame);
    }
    _input.clear();
  }

  bool send(std::string_view name, std::string_view payload) {
    if (_closeSent) {
      return false;
    }
    transcript.sent.push_back(Entry(name, payload));
    return true;
  }

  bool sendPong(std::string_view payload) {
    if (_closeReceived) {
      return false;
    }
    transcript.sent.push_back(Entry("pong", payload));
    return true;
  }

  bool sendClose(uint16_t code, std::string_view reason) {
    if (_closeSent) {
      return false;
    }
    _closeSent = true;
    const ReferenceClose close = ReferenceParseClose(ReferenceClosePayload(code, reason));
    transcript.sent.push_back(CloseEntry("close", close.code, close.reason));
    return true;
  }

  // The transport is closed.
  void close() {
    if (!_reported) {
      transcript.events.push_back(CloseEntry("close", 1006));
    }
  }

  [[nodiscard]] std::string_view input() const noexcept { return _input; }

  [[nodiscard]] bool isClosing() const noexcept { return _closeSent; }

  [[nodiscard]] bool ended() const noexcept { return _ended; }

  Transcript transcript;

 private:
  void fail(uint16_t code) {
    transcript.events.push_back(CloseEntry("error", code));
    sendClose(code, {});
    _ended = true;
    _reported = true;
  }

  void onFrame(const ReferenceFrame& frame) {
    switch (static_cast<Opcode>(frame.opcode)) {
      case Opcode::Ping:
        sendPong(frame.payload);
        transcript.events.push_back(Entry("ping", frame.payload));
        break;
      case Opcode::Pong:
        transcript.events.push_back(Entry("pong", frame.payload));
        break;
      case Opcode::Close:
        onCloseFrame(ReferenceParseClose(frame.payload));
        break;
      default:
        onDataFrame(frame);
        break;
    }
  }

  void onCloseFrame(const ReferenceClose& close) {
    if (!close.valid) {
      fail(close.code);
      return;
    }
    sendClose(close.code, close.reason);
    _closeReceived = true;
    _ended = true;
    _reported = true;
    transcript.events.push_back(CloseEntry("close", close.code, close.reason));
  }

  // A continuation frame outside of a fragmented message, or another data frame inside one.
  [[nodiscard]] bool isOutOfSequence(const ReferenceFrame& frame) const {
    return (static_cast<Opcode>(frame.opcode) == Opcode::Continuation) != _inMessage;
  }

  // The largest data of a message. The limit is for the decompressed message: its compressed data may be a little
  // larger.
  [[nodiscard]] uint64_t maxMessageData(bool compressed) const {
    const uint64_t maxSize = _setup.maxMessageSize;
    return compressed ? maxSize + (maxSize / 8U) + (maxSize / 256U) + 64U : maxSize;
  }

  // What a data frame may add to its message: the rest of the message in progress for a continuation, a whole message
  // otherwise.
  [[nodiscard]] uint64_t messageRoom(const ReferenceFrame& frame) const {
    const bool continues = static_cast<Opcode>(frame.opcode) == Opcode::Continuation && _inMessage;
    return maxMessageData(continues ? _isCompressed : frame.rsv1) - (continues ? _message.size() : 0U);
  }

  void onDataFrame(const ReferenceFrame& frame) {
    if (isOutOfSequence(frame)) {
      fail(1002);
      return;
    }
    if (static_cast<Opcode>(frame.opcode) != Opcode::Continuation) {
      _isText = static_cast<Opcode>(frame.opcode) == Opcode::Text;
      _isCompressed = frame.rsv1;
      _message.clear();
    }
    _inMessage = !frame.fin;
    _message.append(frame.payload);
    if (_message.size() > maxMessageData(_isCompressed)) {
      fail(1009);
      return;
    }
    // Invalid text fails the connection as soon as it is received, unless it is compressed.
    if (_isText && !_isCompressed) {
      const std::size_t tail = ReferenceUtf8Tail(_message);
      if (tail == kInvalidUtf8Prefix || (frame.fin && tail != 0)) {
        fail(1007);
        return;
      }
    }
    if (!frame.fin) {
      return;
    }
#ifdef AERONET_ENABLE_ZLIB
    if (_isCompressed) {
      RawBytes content;
      if (_deflate.decompressor.decompress(AsBytes(_message), content, _setup.maxMessageSize,
                                           _deflate.noContextTakeover) != nullptr) {
        fail(content.size() > _setup.maxMessageSize ? 1009 : 1007);
        return;
      }
      _message = AsStr(content);
      if (_isText && !ReferenceIsUtf8(_message)) {
        fail(1007);
        return;
      }
    }
#endif
    onMessage();
  }

  void onMessage() {
    const std::string_view name = _isText ? "text" : "binary";
    transcript.events.push_back(Entry(name, _message));
    if (_message == kThrowMessage) {
      _ended = true;
      sendClose(1011, {});
    } else if (_message == kCloseMessage) {
      sendClose(1001, "bye");
    } else if (_setup.echo) {
      send(name, _message);
    }
  }

  const HandlerSetup& _setup;
  [[no_unique_address]] PeerDirection _deflate;
  std::string _input;
  std::string _message;
  bool _allowRsv1;
  bool _inMessage{false};
  bool _isText{false};
  bool _isCompressed{false};
  bool _closeSent{false};
  bool _closeReceived{false};
  bool _ended{false};     // the input is ignored
  bool _reported{false};  // the application knows about the end of the connection
};

// ---- The peer of the handler: it encodes the steps, and reads the output of the handler

class Peer {
 public:
  explicit Peer(const HandlerSetup& setup)
      : _setup(setup), _sent(setup, !setup.isServerSide), _received(setup, setup.isServerSide) {}

  void append(const MessageStep& step, std::string& out) {
    std::string content = _generator.make(step.chunks, !step.binary);
    bool compressed = false;
#ifdef AERONET_ENABLE_ZLIB
    if (step.compressed && _setup.deflate) {
      RawBytes buffer;
      ASSERT_EQ(_sent.compressor.compress(AsBytes(content), buffer, _sent.noContextTakeover), nullptr);
      content = AsStr(buffer);
      compressed = true;
    }
#endif
    Opcode opcode = step.binary ? Opcode::Binary : Opcode::Text;
    std::string_view rest = content;
    for (const uint16_t fragmentSize : step.fragmentSizes) {
      const std::string_view fragment = rest.substr(0, fragmentSize);
      rest.remove_prefix(fragment.size());
      appendFrame(out, opcode, fragment, false, compressed);
      if (step.pingBetweenFragments) {
        appendFrame(out, Opcode::Ping, fragment.substr(0, kMaxControlFramePayload), true, false);
      }
      opcode = Opcode::Continuation;
      compressed = false;
    }
    appendFrame(out, opcode, rest, true, compressed);
  }

  void append(const FrameStep& step, std::string& out) {
#ifdef AERONET_ENABLE_ZLIB
    // Below the largest window, what zlib makes of a string repeated from beyond the window depends on its buffers.
    if (step.rsv1 && _setup.deflate && _sent.windowBits != 15) {
      return;
    }
#endif
    appendFrame(out, static_cast<Opcode>(step.opcode), step.payload, step.fin, step.rsv1);
  }

  void append(const CloseStep& step, std::string& out) {
    std::string payload{static_cast<char>(step.code / 256U), static_cast<char>(step.code % 256U)};
    appendFrame(out, Opcode::Close, payload.append(step.reason), true, false);
  }

  static void append(const RawStep& step, std::string& out) { out.append(step.bytes); }

  // Reads the whole frames of 'output', all the bytes sent by the handler: valid ones, its messages not fragmented.
  std::vector<std::string> read(std::string_view output) {
    std::vector<std::string> sent;
    while (!output.empty()) {
      const ReferenceFrame frame =
          ReferenceParseFrame(output, kNoLimit, !_setup.isServerSide, ReferenceEndpoint::HasDeflate(_setup));
      if (frame.status != FrameParseResult::Status::Complete) {
        ADD_FAILURE() << "invalid or truncated frame sent, status " << static_cast<int>(frame.status);
        break;
      }
      EXPECT_TRUE(frame.fin);
      output.remove_prefix(frame.size);
      switch (static_cast<Opcode>(frame.opcode)) {
        case Opcode::Ping:
          sent.push_back(Entry("ping", frame.payload));
          break;
        case Opcode::Pong:
          sent.push_back(Entry("pong", frame.payload));
          break;
        case Opcode::Close: {
          const ReferenceClose close = ReferenceParseClose(frame.payload);
          EXPECT_TRUE(close.valid);
          sent.push_back(CloseEntry("close", close.code, close.reason));
          break;
        }
        default:
          sent.push_back(Entry(static_cast<Opcode>(frame.opcode) == Opcode::Text ? "text" : "binary",
                               frame.rsv1 ? inflate(frame.payload) : frame.payload));
          break;
      }
    }
    return sent;
  }

 private:
  void appendFrame(std::string& out, Opcode opcode, std::string_view payload, bool fin, bool rsv1) const {
    RawBytes frame;
    BuildFrame(frame, opcode, AsBytes(payload), fin, _setup.isServerSide, _setup.maskingKey, rsv1);
    out.append(AsStr(frame));
  }

  std::string inflate([[maybe_unused]] std::string_view compressed) {
    std::string content;
#ifdef AERONET_ENABLE_ZLIB
    RawBytes buffer;
    EXPECT_EQ(_received.decompressor.decompress(AsBytes(compressed), buffer, kNoLimit, _received.noContextTakeover),
              nullptr);
    content = AsStr(buffer);
    EXPECT_GE(content.size(), _setup.minCompressSize);
#endif
    return content;
  }

  const HandlerSetup& _setup;
  [[no_unique_address]] PeerDirection _sent;
  [[no_unique_address]] PeerDirection _received;
  ContentGenerator _generator;
};

// ---- A handler driven as the server and the client do

class HandlerRun {
 public:
  HandlerRun(const HandlerSetup& setup, const std::vector<uint16_t>& readSizes)
      : _setup(setup),
        _readSizes(readSizes),
        _reference(setup),
        _peer(setup),
        _handler(MakeConfig(setup), makeCallbacks()
#ifdef AERONET_ENABLE_ZLIB
                                        ,
                 MakeDeflateParams(setup), setup.sharedStreams ? &_sharedStreams : nullptr
#endif
        ) {
  }

  void run(const std::vector<Step>& steps) {
    for (const Step& step : steps) {
      if (const auto* pLocal = std::get_if<LocalStep>(&step)) {
        ASSERT_NO_FATAL_FAILURE(runLocalStep(*pLocal));
      } else {
        std::string bytes;
        std::visit(
            [this, &bytes]<class StepType>(const StepType& peerStep) {
              if constexpr (!std::is_same_v<StepType, LocalStep>) {
                _peer.append(peerStep, bytes);
              }
            },
            step);
        _reference.receive(bytes);
        ASSERT_NO_FATAL_FAILURE(feed(bytes));
        EXPECT_EQ(AsStr(_input->bytes()), _reference.input()) << "the bytes left are not the ones of a partial frame";
      }
      ASSERT_EQ(_handler.isClosing(), _reference.isClosing());
      ASSERT_EQ(_transcript.events, _reference.transcript.events);
    }
    ASSERT_NO_FATAL_FAILURE(write(kNoLimit));
    _transcript.sent = _peer.read(_output);
    if (_errorMessage.has_value()) {
      // The reason of the failure, also given to the application, is up to the implementation.
      for (std::string& entry : _transcript.sent) {
        if (entry.starts_with("close ") && entry.ends_with(*_errorMessage)) {
          entry.resize(entry.size() - _errorMessage->size());
        }
      }
    }
    EXPECT_EQ(_transcript.sent, _reference.transcript.sent);

    _handler.onTransportClosing();
    _reference.close();
    EXPECT_EQ(_transcript.events, _reference.transcript.events);
    EXPECT_FALSE(_handler.sendBinary({}));
    EXPECT_EQ(_handler.pendingOutputSize(), 0U);
  }

 private:
  WebSocketCallbacks makeCallbacks() {
    WebSocketCallbacks callbacks;
    callbacks.onMessage = [this](std::span<const std::byte> payload, bool isBinary) {
      _transcript.events.push_back(Entry(isBinary ? "binary" : "text", AsStr(payload)));
      if (AsStr(payload) == kThrowMessage) {
        throw std::runtime_error("callback failure");
      }
      if (AsStr(payload) == kCloseMessage) {
        _handler.sendClose(CloseCode::GoingAway, "bye");
      } else if (_setup.echo) {
        isBinary ? _handler.sendBinary(payload) : _handler.sendText(AsStr(payload));
      }
    };
    callbacks.onPing = [this](std::span<const std::byte> payload) {
      _transcript.events.push_back(Entry("ping", AsStr(payload)));
    };
    callbacks.onPong = [this](std::span<const std::byte> payload) {
      _transcript.events.push_back(Entry("pong", AsStr(payload)));
    };
    callbacks.onClose = [this](CloseCode code, std::string_view reason) {
      _transcript.events.push_back(CloseEntry("close", static_cast<uint16_t>(code),
                                              code == CloseCode::AbnormalClosure ? std::string_view{} : reason));
    };
    callbacks.onError = [this](CloseCode code, std::string_view message) {
      _transcript.events.push_back(CloseEntry("error", static_cast<uint16_t>(code)));
      _errorMessage = message;
    };
    return callbacks;
  }

  // The bytes of a step, received in reads of the given sizes. Each read gives a buffer of exactly the bytes not
  // consumed yet, the previous one being freed: AddressSanitizer reports a read past the end or through a stale view.
  void feed(std::string_view bytes) {
    while (!bytes.empty()) {
      const std::size_t readSize =
          _readSizes.empty() ? bytes.size()
                             : std::min<std::size_t>(_readSizes[_nbReads++ % _readSizes.size()], bytes.size());
      _input = std::make_unique<ExactBuffer>(std::string(AsStr(_input->bytes())).append(bytes.substr(0, readSize)));
      bytes.remove_prefix(readSize);
      _now += std::chrono::milliseconds{1};  // read after each poll: later than the previous timeout check
      _lastActivity = _now;

      const std::span<const std::byte> input = _input->bytes();
      const bool wasClosing = _handler.isClosing();
      std::size_t bytesConsumed = input.size();
      try {
        const ProtocolProcessResult result = _handler.processInput(input);
        bytesConsumed = result.bytesConsumed;
        ASSERT_LE(bytesConsumed, input.size());
        if (result.outputRefersToInput) {
          ASSERT_NO_FATAL_FAILURE(write(_setup.writtenInInput));
          _handler.releaseInput();
        }
        if (result.action == ProtocolProcessResult::Action::Close) {
          EXPECT_TRUE(_reference.ended());
          EXPECT_TRUE(_handler.isClosing());
        } else {
          EXPECT_TRUE(wasClosing || !_handler.isClosing() || _handler.hasPendingOutput());
        }
      } catch (const std::runtime_error&) {
        _handler.onInputProcessingException();
        _handler.releaseInput();
      }
      _input = std::make_unique<ExactBuffer>(AsStr(input.subspan(bytesConsumed)));
    }
  }

  // Writes at most 'maxBytes' of the pending output to the peer. What was pending never changes: when the socket would
  // block, OpenSSL keeps the record that it encrypted, and the next write must start with the same bytes.
  void write(std::size_t maxBytes) {
    StringViewBuffer fragments;
    _handler.getPendingOutputFragments(fragments);
    std::string pending;
    for (const std::string_view fragment : fragments) {
      ASSERT_FALSE(fragment.empty());
      pending.append(fragment);
    }
    ASSERT_EQ(pending.size(), _handler.pendingOutputSize());
    ASSERT_EQ(pending.empty(), !_handler.hasPendingOutput());
    ASSERT_TRUE(pending.starts_with(AsStr(_handler.getPendingOutput())));
    ASSERT_TRUE(pending.starts_with(_pending)) << "pending output changed";
    const std::size_t nbWritten = std::min(maxBytes, pending.size());
    if (nbWritten != 0) {
      _output.append(pending, 0, nbWritten);
      _handler.onOutputWritten(nbWritten);
    }
    _pending = pending.substr(nbWritten);
  }

  void runLocalStep(const LocalStep& step) {
    switch (static_cast<LocalAction>(step.action % kNbLocalActions)) {
      case LocalAction::SendText: {
        const ExactBuffer text(_generator.make(step.chunks, true));
        ASSERT_EQ(_handler.sendText(AsStr(text.bytes())), _reference.send("text", AsStr(text.bytes())));
        break;
      }
      case LocalAction::SendBinary: {
        const ExactBuffer data(_generator.make(step.chunks, false));
        ASSERT_EQ(_handler.sendBinary(data.bytes()), _reference.send("binary", AsStr(data.bytes())));
        break;
      }
      case LocalAction::SendPing: {
        const std::string payload = _generator.make(step.chunks, false);
        ASSERT_EQ(_handler.sendPing(AsBytes(payload)),
                  _reference.send("ping", std::string_view(payload).substr(0, 125)));
        break;
      }
      case LocalAction::SendPong: {
        const std::string payload = _generator.make(step.chunks, false);
        ASSERT_EQ(_handler.sendPong(AsBytes(payload)), _reference.sendPong(std::string_view(payload).substr(0, 125)));
        break;
      }
      case LocalAction::SendClose: {
        const std::string reason = _generator.make(step.chunks, true);
        ASSERT_EQ(_handler.sendClose(static_cast<CloseCode>(step.value), reason),
                  _reference.sendClose(step.value, reason));
        break;
      }
      case LocalAction::Write:
        ASSERT_NO_FATAL_FAILURE(write(step.value));
        break;
      case LocalAction::Drain: {
        ASSERT_NO_FATAL_FAILURE(write(step.value));
        HttpMessageData drained;
        const std::size_t pendingSize = _handler.pendingOutputSize();
        ASSERT_EQ(_handler.drainOutputBuffer(drained), pendingSize != 0);
        ASSERT_EQ(drained.remainingSize(), pendingSize);
        _output.append(drained.firstBuffer()).append(drained.secondBuffer());
        ASSERT_FALSE(_handler.hasPendingOutput());
        _pending.clear();
        break;
      }
      case LocalAction::SweepDraining:
        ASSERT_TRUE(_handler.onSweep(_now, true));
        _reference.sendClose(1001, "Server shutting down");
        break;
      case LocalAction::CheckTimeouts: {
        _now += std::chrono::milliseconds(step.value);
        const bool checkDue = _handler.nextTimeoutCheck(_lastActivity) <= _now;
        const auto idleTime = _now - _lastActivity;
        const WebSocketHandler::Timeout timeout = _handler.checkTimeouts(_now, _lastActivity);
        ASSERT_EQ(timeout,
                  idleTime >= kIdleTimeout ? WebSocketHandler::Timeout::Idle : WebSocketHandler::Timeout::None);
        // A Ping once the connection is idle for half of the timeout, once per idle period.
        bool pingDue = idleTime >= kIdleTimeout / 2 && idleTime < kIdleTimeout && _pingedActivity != _lastActivity;
        if (pingDue) {
          pingDue = _reference.send("ping", {});
          _pingedActivity = pingDue ? _lastActivity : _pingedActivity;
        }
        EXPECT_EQ(checkDue, pingDue || idleTime >= kIdleTimeout);
        // The peer has closeTimeout to answer a Close frame.
        const auto deadline = _handler.closeInitiatedAt() + kCloseTimeout;
        const bool waitsForClose = _handler.isClosing() && !_handler.isCloseComplete();
        EXPECT_FALSE(_handler.hasCloseTimedOut(deadline - std::chrono::milliseconds(1)));
        EXPECT_EQ(_handler.onSweep(deadline, false), !waitsForClose);
        if (waitsForClose) {
          EXPECT_EQ(_handler.nextTimeoutCheck(deadline), deadline);
          EXPECT_EQ(_handler.checkTimeouts(deadline, deadline), WebSocketHandler::Timeout::Close);
        }
        break;
      }
    }
  }

  const HandlerSetup& _setup;
  const std::vector<uint16_t>& _readSizes;
  ReferenceEndpoint _reference;
  Peer _peer;
  ContentGenerator _generator;  // of the messages of the handler
  Transcript _transcript;
  std::optional<std::string> _errorMessage;
#ifdef AERONET_ENABLE_ZLIB
  SharedDeflateStreams _sharedStreams;
#endif
  WebSocketHandler _handler;
  std::unique_ptr<ExactBuffer> _input{std::make_unique<ExactBuffer>(std::string_view{})};
  std::string _output;
  std::string _pending;
  std::size_t _nbReads{0};
  std::chrono::steady_clock::time_point _now{std::chrono::hours(1)};
  std::chrono::steady_clock::time_point _lastActivity{_now};
  std::chrono::steady_clock::time_point _pingedActivity;
};

// ---- The fuzz test

// Whatever the peer sends, in any reads, the handler reports the events and sends the frames of the reference endpoint,
// its pending output never changing once it may have been given to the transport.
void HandlerFollowsTheReference(const std::vector<Step>& steps, const HandlerSetup& setup,
                                const std::vector<uint16_t>& readSizes) {
  HandlerRun(setup, readSizes).run(steps);
}

auto StepDomain() {
  return fuzztest::VariantOf(
      fuzztest::StructOf<MessageStep>(
          fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
          fuzztest::OneOf(ChunksDomain(),
                          fuzztest::ElementOf<std::vector<Chunk>>(
                              {{{std::string(kThrowMessage), 0, 0}}, {{std::string(kCloseMessage), 0, 0}}})),
          fuzztest::VectorOf(fuzztest::OneOf(fuzztest::InRange<uint16_t>(0, 200), fuzztest::Arbitrary<uint16_t>()))
              .WithMaxSize(4),
          fuzztest::Arbitrary<bool>()),
      fuzztest::StructOf<FrameStep>(fuzztest::InRange<uint8_t>(0, 15), fuzztest::Arbitrary<bool>(),
                                    fuzztest::Arbitrary<bool>(), fuzztest::String().WithMaxSize(130)),
      fuzztest::StructOf<CloseStep>(
          fuzztest::OneOf(fuzztest::InRange<uint16_t>(999, 1016), fuzztest::Arbitrary<uint16_t>()),
          fuzztest::OneOf(fuzztest::Utf8String(), fuzztest::String().WithMaxSize(123))),
      fuzztest::StructOf<RawStep>(fuzztest::String().WithMaxSize(16)),
      fuzztest::StructOf<LocalStep>(
          fuzztest::InRange<uint8_t>(0, kNbLocalActions - 1U),
          fuzztest::OneOf(fuzztest::InRange<uint16_t>(0, 1100), fuzztest::Arbitrary<uint16_t>()), ChunksDomain()));
}

auto SetupDomain() {
  return fuzztest::StructOf<HandlerSetup>(
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
      fuzztest::OneOf(fuzztest::Just(1U << 20U), fuzztest::InRange<uint32_t>(1, 10000)),
      fuzztest::OneOf(fuzztest::Just(1U << 20U), fuzztest::InRange<uint32_t>(1, 10000)),
      fuzztest::OneOf(fuzztest::Just(0U), fuzztest::InRange<uint32_t>(0, 70000)), fuzztest::Arbitrary<MaskingKey>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::InRange<uint8_t>(8, 15),
      fuzztest::InRange<uint8_t>(8, 15), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
      fuzztest::InRange<uint32_t>(16, 1000));
}

constexpr HandlerSetup kServer{
    .isServerSide = true,
    .echo = true,
    .maxMessageSize = 1U << 20U,
    .maxFrameSize = 1U << 20U,
    .writtenInInput = 1000,
    .maskingKey = 0x3D21FA37U,
    .deflate = false,
    .sharedStreams = false,
    .serverMaxWindowBits = 15,
    .clientMaxWindowBits = 15,
    .serverNoContextTakeover = false,
    .clientNoContextTakeover = false,
    .minCompressSize = 16,
};

LocalStep Local(LocalAction action, uint16_t value = 0, std::vector<Chunk> chunks = {}) {
  return {static_cast<uint8_t>(action), value, std::move(chunks)};
}

std::vector<std::tuple<std::vector<Step>, HandlerSetup, std::vector<uint16_t>>> HandlerSeeds() {
  const auto text = [](std::string literal, std::vector<uint16_t> fragmentSizes = {}) {
    return MessageStep{false, true, {{std::move(literal), 0, 0}}, std::move(fragmentSizes), true};
  };
  const auto large = [](uint16_t length, uint16_t distance) {
    return MessageStep{true, true, {{"abc", distance, length}}, {}, false};
  };
  const std::vector<std::vector<Step>> scenarios{
      {text("Hello"), text("h\xC3\xA9llo w\xC3\xB6rld", {2, 0, 7}), FrameStep{9, true, false, "ping"},
       FrameStep{10, true, false, "pong"}, Local(LocalAction::SendText, 0, {{"hi", 0, 300}}),
       Local(LocalAction::SendPing, 0, {{"", 0, 200}}), CloseStep{1000, "done"}, text("ignored")},
      {large(5000, 0), large(5000, 3), large(4096, 0), Local(LocalAction::Write, 5000), large(34000, 32768),
       Local(LocalAction::Drain, 10), large(600, 0), Local(LocalAction::SendBinary, 0, {{"", 0, 17000}}),
       large(5000, 0), Local(LocalAction::SendClose, 1000, {{"bye", 1, 200}}), text("after"), CloseStep{1000, ""}},
      {text("throw"), text("ignored")},
      {text("close"), text("still received"), FrameStep{9, true, false, "late"}, FrameStep{8, true, false, ""}},
      {FrameStep{1, false, false, "a\xC3"}, FrameStep{0, true, false, "\xA9"}, FrameStep{1, true, false, "\xFF"}},
      {FrameStep{0, true, false, "unexpected"}},
      {FrameStep{2, false, false, "a"}, FrameStep{2, true, false, "b"}},
      {FrameStep{2, true, true, "\xF2\x48\xCD\xC9\xC9\x07"}, FrameStep{2, true, true, "\x07"}},
      {CloseStep{1005, "not allowed"}},
      {Local(LocalAction::CheckTimeouts, 29999), Local(LocalAction::CheckTimeouts, 1),
       Local(LocalAction::CheckTimeouts, 100), FrameStep{10, true, false, ""}, Local(LocalAction::CheckTimeouts, 30000),
       Local(LocalAction::CheckTimeouts, 30000), Local(LocalAction::SweepDraining), RawStep{"\x81"}},
      {RawStep{std::string("\x82\xFF\x00\x00\x00\x01\x00\x00\x00\x00", 10)}},
      // Headers of frames of 6000 bytes: more than a message of 5003 bytes may hold, failed without their payload.
      {FrameStep{2, false, false, "a"}, RawStep{"\x80\xFE\x17\x70"}},
      {FrameStep{2, false, false, "a"}, RawStep{"\x80\x7E\x17\x70"}},
      {RawStep{"\x80\xFE\x17\x70"}},
  };
  std::vector<std::tuple<std::vector<Step>, HandlerSetup, std::vector<uint16_t>>> seeds;
  for (const std::vector<Step>& scenario : scenarios) {
    for (const bool isServerSide : {true, false}) {
      HandlerSetup setup = kServer;
      setup.isServerSide = isServerSide;
      seeds.emplace_back(scenario, setup, std::vector<uint16_t>{});
      setup.deflate = true;
      seeds.emplace_back(scenario, setup, std::vector<uint16_t>{1, 7, 4096});
      setup.sharedStreams = true;
      setup.serverNoContextTakeover = true;
      setup.clientNoContextTakeover = true;
      setup.maxMessageSize = 5003;
      setup.writtenInInput = 0;
      seeds.emplace_back(scenario, setup, std::vector<uint16_t>{65000});
    }
  }
  return seeds;
}

FUZZ_TEST(WebSocketHandlerFuzz, HandlerFollowsTheReference)
    .WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(24), SetupDomain(),
                 fuzztest::VectorOf(fuzztest::OneOf(fuzztest::InRange<uint16_t>(1, 200),
                                                    fuzztest::InRange<uint16_t>(1, 65535)))
                     .WithMaxSize(8))
    .WithSeeds(HandlerSeeds);

}  // namespace
}  // namespace aeronet::websocket::fuzz
