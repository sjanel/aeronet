// Write of a HTTP/1.1 response of a given size by the transports, in the shapes that the server gives them:
//  - a single buffer: head and body stored contiguously, the most common response
//  - the same buffer followed by an empty one: a gather write must not cost more than the write of the single buffer
//  - a head and a body in separate buffers (captured body): a small head is gathered with the start of its body
// and of the DATA frames of a HTTP/2 response, whose size decides how they share the TLS records.
//
// The plain cases write on a socket pair, read back in each iteration. The TLS ones encrypt with OpenSSL, the records
// being discarded instead of written on a socket: they measure the copies and the encryption only.
#include <benchmark/benchmark.h>
#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/base-fd.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include <openssl/bio.h>
#include <openssl/ssl.h>

#include <memory>
#include <utility>

#include "aeronet/test-tls-helper.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-context.hpp"
#include "aeronet/tls-raii.hpp"
#include "aeronet/tls-transport.hpp"
#endif

namespace aeronet {
namespace {

constexpr std::size_t kHeadSize = 180;

enum class Shape : std::uint8_t { SingleBuffer, EmptySecondBuffer, HeadAndBody };

TransportResult WriteResponse(Transport& transport, std::string_view response, Shape shape) {
  if (shape == Shape::SingleBuffer) {
    return transport.write(response);
  }
  const std::size_t firstSize = shape == Shape::EmptySecondBuffer ? response.size() : kHeadSize;
  const std::string_view buffers[]{response.substr(0, firstSize), response.substr(firstSize)};
  return transport.write(std::span<const std::string_view>(buffers));
}

void ResponseSizes(benchmark::Benchmark* bench) {
  // Within a TLS record: from its size (16384 bytes), a buffer is always encrypted in place.
  bench->Arg(256)->Arg(1024)->Arg(4096)->Arg(16000);
}

void BM_PlainWrite(benchmark::State& state, Shape shape) {
  int fds[2];
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
    state.SkipWithError("socketpair() failed");
    return;
  }
  const BaseFd readFd(fds[0]);
  const BaseFd writeFd(fds[1]);
  Transport transport(writeFd.fd());

  const std::string response(static_cast<std::size_t>(state.range(0)), 'r');
  std::string received(response.size(), '\0');
  for ([[maybe_unused]] auto iteration : state) {
    const TransportResult result = WriteResponse(transport, response, shape);
    const auto nbRead = ::recv(readFd.fd(), received.data(), received.size(), MSG_WAITALL);
    if (result.bytesProcessed != response.size() || static_cast<std::size_t>(nbRead) != response.size()) {
      state.SkipWithError("incomplete write");
      break;
    }
  }
  state.SetBytesProcessed(state.iterations() * state.range(0));
}

BENCHMARK_CAPTURE(BM_PlainWrite, SingleBuffer, Shape::SingleBuffer)->Apply(ResponseSizes);
BENCHMARK_CAPTURE(BM_PlainWrite, EmptySecondBuffer, Shape::EmptySecondBuffer)->Apply(ResponseSizes);
BENCHMARK_CAPTURE(BM_PlainWrite, HeadAndBody, Shape::HeadAndBody)->Apply(ResponseSizes);

#ifdef AERONET_ENABLE_OPENSSL
// A server side TLS transport whose handshake is done, discarding the records it writes.
Transport MakeDiscardingTlsTransport() {
  static const TlsContext serverContext([] {
    const auto& [certPem, keyPem] = test::SharedEphemeralCertKey();
    TLSConfig config;
    config.enabled = true;
    config.withCertPem(certPem).withKeyPem(keyPem);
    return config;
  }());
  const SslCtxPtr clientContext(::SSL_CTX_new(::TLS_client_method()), &::SSL_CTX_free);
  ::SSL_CTX_set_verify(clientContext.get(), SSL_VERIFY_NONE, nullptr);

  TlsTransport::SslPtr server(::SSL_new(reinterpret_cast<SSL_CTX*>(serverContext.raw())), &::SSL_free);
  const SslPtr client(::SSL_new(clientContext.get()), &::SSL_free);
  BIO* serverBio = nullptr;
  BIO* clientBio = nullptr;
  if (!server || !client || ::BIO_new_bio_pair(&serverBio, 0, &clientBio, 0) != 1) {
    throw std::runtime_error("failed to create the TLS connection");
  }
  ::SSL_set_bio(server.get(), serverBio, serverBio);
  ::SSL_set_bio(client.get(), clientBio, clientBio);
  ::SSL_set_accept_state(server.get());
  ::SSL_set_connect_state(client.get());
  for (int round = 0; ::SSL_is_init_finished(server.get()) == 0; ++round) {
    if (round == 10) {
      throw std::runtime_error("TLS handshake failed");
    }
    ::SSL_do_handshake(client.get());
    ::SSL_do_handshake(server.get());
  }
  ::SSL_set0_wbio(server.get(), ::BIO_new(::BIO_s_null()));
  return Transport(std::make_unique<TlsTransport>(std::move(server)));
}

void BM_TlsWrite(benchmark::State& state, Shape shape) {
  Transport transport = MakeDiscardingTlsTransport();
  const std::string response(static_cast<std::size_t>(state.range(0)), 'r');
  for ([[maybe_unused]] auto iteration : state) {
    if (WriteResponse(transport, response, shape).bytesProcessed != response.size()) {
      state.SkipWithError("incomplete write");
      break;
    }
  }
  state.SetBytesProcessed(state.iterations() * state.range(0));
}

BENCHMARK_CAPTURE(BM_TlsWrite, SingleBuffer, Shape::SingleBuffer)->Apply(ResponseSizes);
BENCHMARK_CAPTURE(BM_TlsWrite, EmptySecondBuffer, Shape::EmptySecondBuffer)->Apply(ResponseSizes);
BENCHMARK_CAPTURE(BM_TlsWrite, HeadAndBody, Shape::HeadAndBody)->Apply(ResponseSizes);

// How the DATA frames of an HTTP/2 response are cut: of the maximum size (16384 bytes, each one overlapping two TLS
// records with its header), or so that each one ends with a record, the first one behind the HEADERS frame.
enum class DataFraming : std::uint8_t { MaxFrameSize, RecordAligned };

// Write of a HTTP/2 response with a body of the given size, gathered as Http2Connection does.
void BM_TlsWriteDataFrames(benchmark::State& state, DataFraming framing) {
  static constexpr std::size_t kHeadersFrameSize = 60;
  static constexpr std::size_t kFrameHeaderSize = 9;
  static constexpr std::size_t kMaxFrameSize = 16384;
  static constexpr std::size_t kRecordSize = 16384;

  Transport transport = MakeDiscardingTlsTransport();
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  const std::string headers(kHeadersFrameSize + kFrameHeaderSize, 'h');
  const std::string body(bodySize, 'b');
  std::vector<std::string_view> buffers;
  std::size_t nbBytes = 0;
  for (std::size_t pos = 0; pos != bodySize;) {
    const std::string_view frameHeaders =
        std::string_view(headers).substr(pos == 0 ? 0 : kHeadersFrameSize);  // the HEADERS frame before the first one
    const std::size_t maxPayloadSize =
        framing == DataFraming::MaxFrameSize ? kMaxFrameSize : kRecordSize - frameHeaders.size();
    const std::string_view payload = std::string_view(body).substr(pos, maxPayloadSize);
    buffers.push_back(frameHeaders);
    buffers.push_back(payload);
    nbBytes += frameHeaders.size() + payload.size();
    pos += payload.size();
  }
  for ([[maybe_unused]] auto iteration : state) {
    if (transport.write(std::span<const std::string_view>(buffers)).bytesProcessed != nbBytes) {
      state.SkipWithError("incomplete write");
      break;
    }
  }
  state.SetBytesProcessed(state.iterations() * state.range(0));
  const std::size_t nbRecords = (nbBytes + kRecordSize - 1U) / kRecordSize;
  state.counters["records"] = static_cast<double>(nbRecords);
}

void BodySizes(benchmark::Benchmark* bench) { bench->Arg(16000)->Arg(16384)->Arg(65536)->Arg(1U << 20U); }

BENCHMARK_CAPTURE(BM_TlsWriteDataFrames, MaxFrameSize, DataFraming::MaxFrameSize)->Apply(BodySizes);
BENCHMARK_CAPTURE(BM_TlsWriteDataFrames, RecordAligned, DataFraming::RecordAligned)->Apply(BodySizes);
#endif

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
