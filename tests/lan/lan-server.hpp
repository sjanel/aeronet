#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"

namespace aeronet::lan {

struct LanServerOptions {
  // The directory holding the directory of the files of /lan/file (created, then removed with the server): /dev/shm
  // when empty and it exists (the files stay in memory), the temporary directory otherwise.
  std::filesystem::path fileBaseDir;
  // Port of the cleartext listener (HTTP/1.1, h2c with prior knowledge, WebSocket), 0 for an ephemeral one.
  uint16_t port{0};
  // Port of the TLS listener (HTTP/1.1, and h2 by ALPN, with a self-signed certificate), 0 for an ephemeral one.
  uint16_t tlsPort{0};
  // Whether to open the TLS listener (OpenSSL builds only).
  bool enableTls{true};
};

// The server of the LAN tests (tests/lan/lan_test.cpp), meant for another host than its client: a cleartext listener
// and a TLS one, which serve the same routes, without compression:
//  - GET  /lan/info                          JSON object: the address of the client as the server sees it, the kernel
//                                            release and the limits of the locked and socket option memory.
//  - GET  /lan/stats                         ServerStats of the listener, as JSON.
//  - GET  /lan/config                        Config generation last applied by the event loop, in decimal.
//  - PUT  /lan/config[?name=value&...]       Replaces the configuration of the listener by its initial one with these
//                                            values (see ApplyConfigParams() in lan-server.cpp) and returns its
//                                            generation, in decimal. Wait until GET /lan/config reaches it before
//                                            opening the connections that must see it.
//  - GET  /lan/bytes?size=N[&seed=S]         The payload of S (lan-payload.hpp), in memory.
//  - GET  /lan/file?size=N[&seed=S]          The payload of S, as a file (sendfile(), kTLS).
//  - GET  /lan/stream?chunks=C&chunkSize=N[&seed=S][&chunked=1]
//                                            The payload of S written by an HttpResponseWriter in C writes, with a
//                                            Content-Length unless chunked=1.
//  - POST /lan/digest                        "<size> <FNV-1a 64>" of the request body, in decimal.
//  - /lan/ws                                 WebSocket echo.
class LanServer {
 public:
  // Opens the listeners (throws if a port cannot be bound) without running them.
  explicit LanServer(const LanServerOptions& options);

  LanServer(const LanServer&) = delete;
  LanServer(LanServer&&) = delete;
  LanServer& operator=(const LanServer&) = delete;
  LanServer& operator=(LanServer&&) = delete;

  // Stops the listeners, and removes the directory of the files.
  ~LanServer();

  // Port of the cleartext listener.
  [[nodiscard]] uint16_t port() const noexcept { return _plain.server->port(); }

  // Port of the TLS listener, 0 without it.
  [[nodiscard]] uint16_t tlsPort() const noexcept { return _tls.server ? _tls.server->port() : uint16_t{0}; }

  // Directory of the files served by /lan/file.
  [[nodiscard]] const std::filesystem::path& fileDir() const noexcept { return _fileDir.path(); }

  // Runs the listeners on background threads.
  void start() const;

  // Runs the listeners until stop(), or until SIGINT / SIGTERM once SignalHandler::Enable() was called.
  void run() const;

  // Stops the listeners.
  void stop() const noexcept;

 private:
  // A directory created in 'baseDir' (see LanServerOptions::fileBaseDir), removed with its content on destruction.
  class OwnedDir {
   public:
    explicit OwnedDir(const std::filesystem::path& baseDir);

    OwnedDir(const OwnedDir&) = delete;
    OwnedDir(OwnedDir&&) = delete;
    OwnedDir& operator=(const OwnedDir&) = delete;
    OwnedDir& operator=(OwnedDir&&) = delete;

    ~OwnedDir();

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return _path; }

   private:
    std::filesystem::path _path;
  };

  struct Listener {
    HttpServerConfig initialConfig;
    uint64_t postedConfigGeneration{0};
    uint64_t appliedConfigGeneration{0};
    std::unique_ptr<SingleHttpServer> server;
    bool isTls{false};
  };

  void open(Listener& listener, HttpServerConfig config, bool isTls);

  Router makeRouter(Listener& listener);

  static HttpResponse Configure(Listener& listener, const HttpRequestView& req);

  // Path of the file of the payload of 'seed' of 'size' bytes, created if needed. Throws on failure.
  std::filesystem::path payloadFile(std::size_t size, uint64_t seed);

  // Destroyed last: after the listeners, which may still send its files.
  OwnedDir _fileDir;
  std::mutex _fileMutex;
  Listener _plain;
  Listener _tls;
};

}  // namespace aeronet::lan
