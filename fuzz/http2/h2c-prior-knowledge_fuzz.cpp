#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/raw-bytes.hpp"
#include "connection-loopback.hpp"
#include "fuzz-router.hpp"
#include "http1/http1-fuzz-dictionary.hpp"
#include "http2-fuzz-peer.hpp"

namespace aeronet::http2::fuzz {
namespace {

// ---- The bytes of a connection

// The first 'length' bytes of the connection preface (all of them from its size on), byte 'changedPos' xored with
// 'changedBits' when it is one of them.
struct PrefaceStep {
  uint8_t length;
  uint8_t changedPos;
  uint8_t changedBits;
};

// Any bytes: HTTP/1.1 requests, or pieces of the preface.
struct BytesStep {
  std::string bytes;
};

using Step = std::variant<PrefaceStep, BytesStep, SettingsStep, HeadersStep, DataStep, PingStep, WindowUpdateStep,
                          RstStreamStep, GoAwayStep, RawFrameStep>;

void Append(Peer& /*peer*/, const PrefaceStep& step, RawBytes& out) {
  std::string preface(kConnectionPreface.substr(0, step.length));
  if (step.changedPos < preface.size()) {
    preface[step.changedPos] = static_cast<char>(preface[step.changedPos] ^ step.changedBits);
  }
  out.append(AsBytes(preface));
}

void Append(Peer& /*peer*/, const BytesStep& step, RawBytes& out) { out.append(AsBytes(step.bytes)); }

template <class FrameStep>
void Append(Peer& peer, const FrameStep& step, RawBytes& out) {
  peer.append(step, kInitialMaxFrameSize, out);
}

// The bytes of a connection of a client: its steps, the frames encoded by an HPACK encoder using the default table
// size of the server.
std::string ConnectionBytes(const std::vector<Step>& steps) {
  Peer peer(Http2Config{}.headerTableSize);
  RawBytes out;
  for (const Step& step : steps) {
    std::visit([&peer, &out](const auto& stepAlternative) { Append(peer, stepAlternative, out); }, step);
  }
  return {reinterpret_cast<const char*>(out.data()), out.size()};
}

// ---- The server

// The server configuration fields that change when the input is read and served: the read budget of an event (its
// input deferred once used up), the limit of a request head, and the requests that a connection serves.
struct ServerSetup {
  uint32_t maxPerEventReadBytes;
  uint32_t maxHeaderBytes;
  uint32_t maxRequestsPerConnection;
  bool enableKeepAlive;
};

HttpServerConfig MakeConfig(const ServerSetup& setup, bool enableH2c) {
  HttpServerConfig config;
  config.maxPerEventReadBytes = setup.maxPerEventReadBytes;
  config.minReadChunkBytes = std::min(config.minReadChunkBytes, setup.maxPerEventReadBytes);
  config.maxHeaderBytes = setup.maxHeaderBytes;
  config.maxRequestsPerConnection = setup.maxRequestsPerConnection;
  config.enableKeepAlive = setup.enableKeepAlive;
  config.http2.enableH2c = enableH2c;
  config.validate();
  return config;
}

// The output of a plaintext connection receiving 'input' in reads of 'readSizes' bytes (the rest in a last read), its
// client then closing it. With 'startHttp2', the connection speaks HTTP/2 from its first byte, without looking for the
// preface (ConnectionLoopback::startHttp2()).
std::string Serve(std::string_view input, const std::vector<uint16_t>& readSizes, const HttpServerConfig& config,
                  bool startHttp2) {
  ::aeronet::test::ConnectionLoopback loop(config, ::aeronet::fuzz::FuzzRouter());
  if (startHttp2) {
    loop.startHttp2();
  }
  auto readSizeIt = readSizes.begin();
  while (!input.empty()) {
    const std::size_t readSize =
        readSizeIt == readSizes.end() ? input.size() : std::min<std::size_t>(*readSizeIt++, input.size());
    loop.feed(input.substr(0, readSize));
    input.remove_prefix(readSize);
  }
  loop.closeClient();
  EXPECT_TRUE(loop.closed()) << "the connection is not closed after its client";
  EXPECT_EQ(loop.nbExceptions(), 0);
  return loop.takeOutput();
}

// Whether 'output' starts with the SETTINGS frame of an HTTP/2 server.
bool StartsWithServerSettings(std::string_view output) {
  if (output.size() < FrameHeader::kSize) {
    return false;
  }
  const FrameHeader header = ParseFrameHeader(AsBytes(output));
  return header.type() == FrameType::Settings && header.streamId() == 0 &&
         (header.flags() & FrameFlags::SettingsAck) == 0;
}

// ---- The fuzz test

// A plaintext connection speaks HTTP/2 exactly when it starts with the connection preface (RFC 9113 §3.3), whatever
// its reads: it is then served as a connection speaking HTTP/2 from its first byte (as after ALPN), and otherwise as by
// a server without h2c, but for a beginning of the preface, which the server waits to complete.
void ProtocolDependsOnTheFirstBytesOnly(const std::vector<Step>& steps, const std::vector<uint16_t>& readSizes,
                                        const ServerSetup& setup) {
  const std::string input = ConnectionBytes(steps);
  const std::string output = Serve(input, readSizes, MakeConfig(setup, true), false);
  if (input.starts_with(kConnectionPreface)) {
    EXPECT_TRUE(StartsWithServerSettings(output)) << "no HTTP/2 output for an input starting with the preface";
    EXPECT_EQ(output, Serve(input, readSizes, MakeConfig(setup, true), true))
        << "served unlike a connection speaking HTTP/2 from its first byte";
  } else if (kConnectionPreface.starts_with(input)) {
    EXPECT_TRUE(output.empty()) << "a beginning of the preface is answered: " << ::testing::PrintToString(output);
  } else {
    EXPECT_EQ(output, Serve(input, readSizes, MakeConfig(setup, false), false)) << "served unlike a server without h2c";
  }
}

// ---- Domains

// The tokens of HTTP/1.1 requests, and the pieces of the preface, which starts like one ("PRI * HTTP/2.0\r\n\r\n").
std::vector<std::string> H2cDictionary() {
  std::vector<std::string> dictionary = ::aeronet::fuzz::Http1Dictionary();
  dictionary.emplace_back(kConnectionPreface);
  dictionary.emplace_back("PRI");
  dictionary.emplace_back("PRI * HTTP/2.0\r\n\r\n");
  dictionary.emplace_back("SM\r\n\r\n");
  return dictionary;
}

auto StepDomain() {
  return fuzztest::VariantOf(
      fuzztest::StructOf<PrefaceStep>(
          fuzztest::OneOf(fuzztest::InRange<uint8_t>(0, static_cast<uint8_t>(kConnectionPreface.size())),
                          fuzztest::Just(static_cast<uint8_t>(kConnectionPreface.size()))),
          fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>()),
      fuzztest::StructOf<BytesStep>(fuzztest::String().WithMaxSize(1024).WithDictionary(H2cDictionary())),
      SettingsStepDomain(), HeadersStepDomain(), DataStepDomain(), PingStepDomain(), WindowUpdateStepDomain(),
      RstStreamStepDomain(), GoAwayStepDomain(), RawFrameStepDomain());
}

auto ServerSetupDomain() {
  return fuzztest::StructOf<ServerSetup>(
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 64), fuzztest::InRange<uint32_t>(1, 1U << 17U)),
      fuzztest::InRange<uint32_t>(128, 16384), fuzztest::InRange<uint32_t>(1, 100), fuzztest::Arbitrary<bool>());
}

constexpr ServerSetup kDefaultSetup{
    .maxPerEventReadBytes = 128U << 10U,
    .maxHeaderBytes = 8192,
    .maxRequestsPerConnection = 100,
    .enableKeepAlive = true,
};

constexpr PrefaceStep kPreface{static_cast<uint8_t>(kConnectionPreface.size()), 0, 0};

HeadersStep Request(uint32_t streamId, std::string_view path, bool endStream = true) {
  return {streamId,
          endStream,
          false,
          0,
          0,
          16384,
          {{":method", endStream ? "GET" : "POST"},
           {":scheme", "http"},
           {":authority", "h"},
           {":path", std::string(path)}}};
}

// Connections of an HTTP/2 client with prior knowledge (requests to the routes of FuzzRouter(), a connection error),
// of HTTP/1.1 clients sending the preface after a request or an empty line, and of clients sending the beginning of
// the preface, or bytes diverging from it.
std::vector<std::tuple<std::vector<Step>, std::vector<uint16_t>, ServerSetup>> Seeds() {
  const std::vector<std::vector<Step>> stepLists{
      {kPreface, SettingsStep{false, {}}, Request(1, "/echo"), Request(3, "/stream", false),
       DataStep{3, true, false, 0, "body"}, PingStep{false, 7}},
      {kPreface, SettingsStep{false, {{4, 100}}}, Request(1, "/async", false), DataStep{1, false, false, 0, "a"},
       WindowUpdateStep{0, 1000}, DataStep{1, true, false, 0, "b"}},
      {kPreface, RawFrameStep{4, 0, 1, "not a settings frame on stream 1"}},
      {kPreface, BytesStep{"GET /echo HTTP/1.1\r\nHost: h\r\n\r\n"}},
      {BytesStep{"GET /echo HTTP/1.1\r\nHost: h\r\n\r\n"}, kPreface, SettingsStep{false, {}}, Request(1, "/echo")},
      {BytesStep{"POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 24\r\n\r\n"}, kPreface},
      {BytesStep{"\r\n"}, kPreface, SettingsStep{false, {}}},
      {PrefaceStep{18, 0, 0}},
      {PrefaceStep{3, 0, 0}},
      {PrefaceStep{24, 11, 3}, BytesStep{"Host: h\r\n\r\n"}},
      {BytesStep{"PRI * HTTP/1.1\r\nHost: h\r\n\r\nGET /echo HTTP/1.1\r\nHost: h\r\n\r\n"}},
      {PrefaceStep{20, 19, 1}, BytesStep{"GET /echo HTTP/1.1\r\nHost: h\r\n\r\n"}},
  };
  ServerSetup tinyBudget = kDefaultSetup;
  tinyBudget.maxPerEventReadBytes = 1;
  ServerSetup oneRequest = kDefaultSetup;
  oneRequest.maxRequestsPerConnection = 1;
  oneRequest.maxHeaderBytes = 128;
  std::vector<std::tuple<std::vector<Step>, std::vector<uint16_t>, ServerSetup>> seeds;
  for (const std::vector<Step>& steps : stepLists) {
    seeds.emplace_back(steps, std::vector<uint16_t>{}, kDefaultSetup);
    seeds.emplace_back(steps, std::vector<uint16_t>(64, 1), kDefaultSetup);
    seeds.emplace_back(steps, std::vector<uint16_t>{4, 19, 1, 30}, tinyBudget);
    seeds.emplace_back(steps, std::vector<uint16_t>{31, 2, 23}, oneRequest);
  }
  return seeds;
}

FUZZ_TEST(H2cPriorKnowledgeFuzz, ProtocolDependsOnTheFirstBytesOnly)
    .WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(16),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 2048)), ServerSetupDomain())
    .WithSeeds(Seeds);

}  // namespace
}  // namespace aeronet::http2::fuzz
