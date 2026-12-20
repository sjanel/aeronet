#include "aeronet/internal/protocol-dispatch.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/router.hpp"
#include "connection-loopback.hpp"

namespace aeronet::test {
namespace {

using http2::kConnectionPreface;

constexpr std::string_view kBody = "served";

// A route answering its requests with kBody, whatever their protocol.
Router BodyRouter() {
  Router router;
  router.setPath(http::Method::GET, "/body", [](const HttpRequestView& /*req*/) { return HttpResponse(kBody); });
  return router;
}

// The bytes of an HTTP/2 client with prior knowledge: its connection preface (with an empty SETTINGS frame), then a GET
// request of /body on stream 1.
std::string H2cClientBytes() {
  RawBytes bytes;
  bytes.append(std::as_bytes(std::span<const char>(kConnectionPreface)));
  RawBytes block;
  for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{":method", "GET"},
                                    {":scheme", "http"},
                                    {":authority", "h"},
                                    {":path", "/body"}}) {
    http2::AppendLiteralField(block, name, value);
  }
  std::byte header[http2::FrameHeader::kSize];
  http2::WriteFrameHeader(header, http2::FrameHeader(0, http2::FrameType::Settings, http2::FrameFlags::None, 0));
  bytes.append(std::span<const std::byte>(header));
  http2::WriteFrameHeader(header, http2::FrameHeader(static_cast<uint32_t>(block.size()), http2::FrameType::Headers,
                                                     http2::ComputeHeaderFrameFlags(true, true), 1));
  bytes.append(std::span<const std::byte>(header));
  bytes.append(block);
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// The output of a connection receiving 'input' in reads of 'pieceSizes' bytes (the rest in a last read), its client
// then closing it. With 'startHttp2', the connection speaks HTTP/2 from its first byte
// (ConnectionLoopback::startHttp2()).
std::string Serve(std::string_view input, std::initializer_list<std::size_t> pieceSizes = {},
                  HttpServerConfig config = HttpServerConfig(), bool startHttp2 = false) {
  ConnectionLoopback loop(std::move(config), BodyRouter());
  if (startHttp2) {
    loop.startHttp2();
  }
  for (const std::size_t pieceSize : pieceSizes) {
    loop.feed(input.substr(0, pieceSize));
    input.remove_prefix(std::min(pieceSize, input.size()));
  }
  loop.feed(input);
  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  return loop.takeOutput();
}

// Whether 'output' is the one of an HTTP/2 server: it starts with its SETTINGS frame.
bool IsHttp2Output(std::string_view output) {
  if (output.size() < http2::FrameHeader::kSize) {
    return false;
  }
  const http2::FrameHeader header = http2::ParseFrameHeader(std::as_bytes(std::span<const char>(output)));
  return header.type() == http2::FrameType::Settings && header.streamId() == 0 &&
         (header.flags() & http2::FrameFlags::SettingsAck) == 0;
}

TEST(ProtocolDispatchTest, H2cPrefaceSwitchesToHttp2WhateverItsReads) {
  const std::string input = H2cClientBytes();
  const std::string whole = Serve(input);
  EXPECT_TRUE(IsHttp2Output(whole));
  EXPECT_TRUE(whole.contains(kBody));
  // As a connection speaking HTTP/2 from its first byte.
  EXPECT_EQ(Serve(input, {}, HttpServerConfig(), true), whole);
  for (const std::size_t pieceSize : {1U, 3U, 4U, 5U, 23U, 24U, 25U, 40U}) {
    EXPECT_EQ(Serve(input, {pieceSize}), whole) << pieceSize;
  }
  EXPECT_EQ(Serve(input, {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}), whole);
}

TEST(ProtocolDispatchTest, H2cPrefaceDeferredByTheFairnessBudgetSwitchesToHttp2) {
  // The beginning of the preface uses up the read budget of the event: its input is resumed later, still waiting for
  // the rest of the preface, which HTTP/1.1 would answer as a request ("PRI * HTTP/2.0").
  HttpServerConfig config;
  config.maxPerEventReadBytes = 1;
  config.minReadChunkBytes = 1;
  const std::string input = H2cClientBytes();
  const std::string output = Serve(input, {}, config);
  EXPECT_TRUE(IsHttp2Output(output));
  EXPECT_TRUE(output.contains(kBody));
}

TEST(ProtocolDispatchTest, H2cPrefaceAfterAnHttp1RequestIsAnHttp1Request) {
  // Prior knowledge applies to the first bytes of a connection only (RFC 9113 §3.3): received in the read of the
  // request before it or in its own, the preface is an HTTP/1.1 request, refused.
  static constexpr std::string_view kRequest = "GET /body HTTP/1.1\r\nHost: h\r\n\r\n";
  const std::string input = std::string(kRequest).append(H2cClientBytes());
  const std::string whole = Serve(input);
  EXPECT_TRUE(whole.starts_with("HTTP/1.1 200 ")) << whole;
  const std::size_t secondResponse = whole.find("HTTP/1.1 ", 1);
  ASSERT_NE(secondResponse, std::string::npos) << whole;
  EXPECT_FALSE(whole.substr(secondResponse).starts_with("HTTP/1.1 200 ")) << whole;
  for (const std::size_t pieceSize : {kRequest.size(), kRequest.size() + 1U, kRequest.size() + 4U}) {
    EXPECT_EQ(Serve(input, {pieceSize}), whole) << pieceSize;
  }
}

TEST(ProtocolDispatchTest, H2cPrefaceAfterAnEmptyLineIsAnHttp1Request) {
  // The empty line before a request line is consumed with the first byte that follows it: the preface no longer starts
  // the input buffer then, but it does not start the connection either.
  const std::string input = std::string("\r\n").append(H2cClientBytes());
  const std::string whole = Serve(input);
  EXPECT_TRUE(whole.starts_with("HTTP/1.1 ")) << whole;
  for (const std::size_t pieceSize : {2U, 3U, 5U}) {
    EXPECT_EQ(Serve(input, {pieceSize}), whole) << pieceSize;
  }
}

TEST(ProtocolDispatchTest, H2cPrefaceIsAnHttp1RequestWhenH2cIsDisabled) {
  const std::string input = H2cClientBytes();
  for (const bool enableHttp2 : {false, true}) {
    HttpServerConfig config;
    config.http2.enable = enableHttp2;
    config.http2.enableH2c = false;
    const std::string output = Serve(input, {}, config);
    EXPECT_TRUE(output.starts_with("HTTP/1.1 ")) << enableHttp2 << ' ' << output;
  }
}

TEST(ProtocolDispatchTest, BeginningOfH2cPrefaceWaitsForItsEnd) {
  // A complete HTTP/1.1 head, but the beginning of the preface: the server waits for the rest, and the client closes.
  static constexpr std::string_view kBeginning = kConnectionPreface.substr(0, 18);
  ASSERT_TRUE(kBeginning.ends_with("\r\n\r\n"));
  ConnectionLoopback loop(HttpServerConfig(), BodyRouter());
  loop.feed(kBeginning);
  EXPECT_TRUE(loop.takeOutput().empty());
  EXPECT_FALSE(loop.closed());
  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  EXPECT_TRUE(loop.takeOutput().empty());
}

TEST(ProtocolDispatchTest, BytesDivergingFromTheH2cPrefaceAreAnsweredAtOnce) {
  // Shorter than the preface, but no longer its beginning: an HTTP/1.1 request, answered without waiting for more.
  for (const std::string_view request : {"PRI * HTTP/1.1\r\nHost: h\r\n\r\n", "GET /body HTTP/1.1\r\n\r\n"}) {
    ConnectionLoopback loop(HttpServerConfig(), BodyRouter());
    loop.feed(request);
    EXPECT_TRUE(loop.takeOutput().starts_with("HTTP/1.1 ")) << request;
  }
}

}  // namespace
}  // namespace aeronet::test
