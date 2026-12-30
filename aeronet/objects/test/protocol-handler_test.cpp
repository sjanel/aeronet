#include "aeronet/protocol-handler.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/transport-result.hpp"

namespace aeronet {

namespace {

// Minimal handler relying on the default implementations of IProtocolHandler: its output is one contiguous buffer.
class StringOutputHandler final : public IProtocolHandler {
 public:
  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::WebSocket; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> data) override {
    output.append(reinterpret_cast<const char*>(data.data()), data.size());
    return ProtocolProcessResult{.bytesConsumed = data.size()};
  }

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override {
    return std::as_bytes(std::span<const char>(output.data() + offset, output.size() - offset));
  }

  void onOutputWritten(std::size_t bytesWritten) override { offset += bytesWritten; }

  void onTransportClosing() override {}

  std::string output;
  std::size_t offset{0};
};

}  // namespace

TEST(ProtocolHandlerTest, ProcessResultDefaults) {
  const ProtocolProcessResult result;
  EXPECT_EQ(result.bytesConsumed, 0U);
  EXPECT_EQ(result.action, ProtocolProcessResult::Action::Continue);
  EXPECT_FALSE(result.outputRefersToInput);
}

TEST(ProtocolHandlerTest, DefaultFragmentsAreThePendingOutput) {
  StringOutputHandler handler;
  handler.output = "frame data";
  handler.onOutputWritten(6);

  EXPECT_TRUE(handler.hasPendingOutput());
  EXPECT_EQ(handler.pendingOutputSize(), 4U);
  StringViewBuffer fragments;
  fragments.push_back("stale");
  EXPECT_FALSE(handler.getPendingOutputFragments(fragments));
  ASSERT_EQ(fragments.size(), 1U);
  EXPECT_EQ(*fragments.data(), "data");
  // No file in its output.
  EXPECT_EQ(handler.sendFileRegion().want, TransportHint::Error);

  // Without output referring to its input, releasing the input changes nothing.
  handler.releaseInput();
  EXPECT_EQ(handler.pendingOutputSize(), 4U);
}

// By default, no output is written with MSG_ZEROCOPY: its memory is reused once written.
TEST(ProtocolHandlerTest, DefaultOutputIsNotWrittenWithZerocopy) {
  StringOutputHandler handler;
  handler.output = std::string(100000, 'a');
  StringViewBuffer fragments;
  RawChars copies;
  EXPECT_EQ(handler.getZerocopyOutput(fragments, copies, 1, 1U << 20U).size, 0U);
  handler.onZerocopyOutputWritten(99999);
  EXPECT_EQ(handler.pendingOutputSize(), 1U);
}

TEST(ProtocolHandlerTest, DefaultDiscardWritesOffThePendingOutput) {
  StringOutputHandler handler;
  handler.output = "to discard";
  handler.discardPendingOutput();
  EXPECT_FALSE(handler.hasPendingOutput());
  handler.discardPendingOutput();
  EXPECT_EQ(handler.offset, handler.output.size());
}

// The state of a protocol whose input processing threw is unknown: by default, its pending output is not written.
TEST(ProtocolHandlerTest, DefaultInputProcessingExceptionDiscardsThePendingOutput) {
  StringOutputHandler handler;
  handler.output = "half-built frames";
  handler.onInputProcessingException();
  EXPECT_FALSE(handler.hasPendingOutput());
}

TEST(ProtocolHandlerTest, DefaultDrainCopiesThePendingOutput) {
  StringOutputHandler handler;
  HttpMessageData dest;
  EXPECT_FALSE(handler.drainOutputBuffer(dest));

  handler.output = "abcdef";
  handler.onOutputWritten(2);
  EXPECT_TRUE(handler.drainOutputBuffer(dest));
  EXPECT_EQ(dest.firstBuffer(), "cdef");
  EXPECT_FALSE(handler.hasPendingOutput());
}

// By default, a handler has no timer and no request keeping its connection out of the keep-alive idle timeout.
TEST(ProtocolHandlerTest, DefaultSweepKeepsTheConnectionWithoutOutput) {
  StringOutputHandler handler;
  EXPECT_TRUE(handler.onSweep(std::chrono::steady_clock::now(), false));
  EXPECT_TRUE(handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_FALSE(handler.hasRequestsInProgress());
}

// By default, a handler has nothing to tell its peer before the keep-alive idle timeout closes its connection.
TEST(ProtocolHandlerTest, DefaultKeepAliveTimeoutQueuesNothing) {
  StringOutputHandler handler;
  handler.onKeepAliveTimeout();
  EXPECT_FALSE(handler.hasPendingOutput());
}

}  // namespace aeronet
