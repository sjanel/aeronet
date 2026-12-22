#include "aeronet/multi-http-server.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "aeronet/builtin-probes-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/lifecycle.hpp"
#include "aeronet/log.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router-update-proxy.hpp"
#include "aeronet/router.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/server-lifecycle-tracker.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_GLAZE
#include <filesystem>

#include "aeronet/config-file.hpp"
#include "aeronet/server-config-loader.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/duration-string.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#include "aeronet/tls-ticket-key-store.hpp"

#endif

namespace aeronet {

struct MultiHttpServer::HandleState {
  void notify() {
    {
      std::scoped_lock lock(mutex);
      if (completed) {
        return;
      }
      completed = true;
    }
    cv.notify_all();
  }

  void wait() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this] { return completed; });
  }

  // Stops every server of the group. Invoked by AsyncHandle::stop(), by the worker stop predicates and by the
  // stop-token binding - never once the servers may be destroyed (~MultiHttpServer, restart): this requires
  // MultiHttpServer::stop() or !isRunning(), so the live handle has completed, and every caller is then latched
  // (AsyncHandle::_stopCalled, ControlBlock::stopRequested).
  void stopServers() const noexcept {
    std::ranges::for_each(servers, [](SingleHttpServer* srv) { srv->stop(); });
  }

  // Workers + optional dedicated probe listener: launched, stopped and joined uniformly.
  vector<SingleHttpServer*> servers;
  std::mutex mutex;
  std::condition_variable cv;
  bool completed{false};
};

// Aggregated, read-only snapshot of the worker event loops consulted by the dedicated probe listener. The vector of
// Lifecycle pointers is repopulated on every start() (workers are rebuilt), while the shared_ptr keeps the object
// alive for as long as the probe route handlers (which capture it) exist.
struct MultiHttpServer::ProbeState {
  // Readiness: the pod can serve traffic if any worker is accepting normal traffic (all draining => not ready).
  [[nodiscard]] bool ready() const noexcept {
    return std::ranges::any_of(workers, [](const internal::Lifecycle* lc) { return lc->ready(); });
  }

  // Startup: the pod has started once any worker has entered its event loop.
  [[nodiscard]] bool started() const noexcept {
    return std::ranges::any_of(workers, [](const internal::Lifecycle* lc) { return lc->started(); });
  }

  // Liveness (heartbeat): the pod is live unless EVERY worker loop has stopped making progress beyond the threshold.
  // Each worker publishes a heartbeat at the top of every event loop iteration (internal::Lifecycle::loopHeartbeat);
  // a loop stuck inside a request handler (or otherwise not polling) stops advancing it. Live if at least one worker
  // is idle or still progressing, so a busy-but-progressing worker (or a free sibling) keeps the pod alive while a
  // full deadlock across all workers trips it.
  [[nodiscard]] bool live() const noexcept {
    // The probe listener is only built alongside a non-empty worker pool (see buildProbeServerIfEnabled).
    assert(!workers.empty());
    // Steady clock reading expressed in nanoseconds since its epoch, as a plain integer suitable for a lock-free
    // atomic.
    const std::int64_t nowNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    return std::ranges::any_of(
        workers, [&](const internal::Lifecycle* lc) { return lc->loopHealthy(nowNs, livenessThresholdNs); });
  }

  vector<const internal::Lifecycle*> workers;
  std::int64_t livenessThresholdNs{0};
};

MultiHttpServer::AsyncHandle::AsyncHandle(vector<SingleHttpServer::AsyncHandle> serverHandles,
                                          std::shared_ptr<ControlBlock> control, std::shared_ptr<HandleState> state,
                                          std::shared_ptr<void> stopTokenBinding)
    : _serverHandles(std::move(serverHandles)),
      _control(std::move(control)),
      _state(std::move(state)),
      _stopTokenBinding(std::move(stopTokenBinding)),
      _active(true) {}

MultiHttpServer::AsyncHandle::AsyncHandle(AsyncHandle&& other) noexcept
    : _serverHandles(std::move(other._serverHandles)),
      _control(std::move(other._control)),
      _state(std::move(other._state)),
      _stopTokenBinding(std::move(other._stopTokenBinding)),
      _stopCalled(other._stopCalled.exchange(true, std::memory_order_relaxed)),
      _active(std::exchange(other._active, false)) {}

MultiHttpServer::AsyncHandle& MultiHttpServer::AsyncHandle::operator=(AsyncHandle&& other) noexcept {
  if (this != &other) [[likely]] {
    stop();

    _serverHandles = std::move(other._serverHandles);
    _control = std::move(other._control);
    _state = std::move(other._state);
    _stopTokenBinding = std::move(other._stopTokenBinding);
    _stopCalled.store(other._stopCalled.exchange(true, std::memory_order_relaxed), std::memory_order_relaxed);
    _active = std::exchange(other._active, false);
  }
  return *this;
}

void MultiHttpServer::AsyncHandle::stop() noexcept {
  if (_stopCalled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  if (_control) {
    _control->stopRequested.store(true, std::memory_order_relaxed);
    _control->lifecycleTracker.notifyStopRequested();
  }

  if (_state) {
    _state->stopServers();
  }

  std::ranges::for_each(_serverHandles, [](auto& handle) { handle.stop(); });

  // Collect any stored errors before clearing the handles so rethrowIfError() can still report them after stop()
  // returns.
  for (auto& handle : _serverHandles) {
    try {
      handle.rethrowIfError();
    } catch (...) {
      if (!_storedError) {
        _storedError = std::current_exception();
      }
    }
  }

  // Clear the local thread vector to reflect there are no active background threads and signal completion, then release
  // the shared per-start state. Any weak_ptr held by the MultiHttpServer instance then expires - unless a stop-token
  // binding still references the state, mirroring the previous stop-callback lifetime exactly.
  _serverHandles.clear();
  notifyCompletion();
  _state.reset();
}

void MultiHttpServer::AsyncHandle::rethrowIfError() {
  // Check stored error from a previous stop() call first.
  if (_storedError) {
    std::rethrow_exception(_storedError);
  }
  std::ranges::for_each(_serverHandles, [](auto& handle) { handle.rethrowIfError(); });
}

void MultiHttpServer::AsyncHandle::notifyCompletion() noexcept {
  if (_state) {
    _state->notify();
  }
}

bool MultiHttpServer::AsyncHandle::started() const noexcept {
  return std::ranges::any_of(_serverHandles, [](const auto& handle) { return handle.started(); });
}

MultiHttpServer::MultiHttpServer(HttpServerConfig cfg, Router router) {
  auto threadCount = cfg.nbThreads;
  if (threadCount == 0) {
    // hardware_concurrency() returns unsigned int but is in practice <= a few thousand on the largest machines,
    // well within the 16-bit nbThreads range.
    threadCount = SafeCast<decltype(threadCount)>(std::thread::hardware_concurrency());
    if (threadCount == 0) {
      threadCount = 1;
      log::warn("Unable to detect the number of available processors for HttpServer - defaults to {}", threadCount);
    }
    log::debug("HttpServer auto-thread constructor detected hw_concurrency={}", threadCount);
  }

  _servers.reserve(static_cast<decltype(_servers)::size_type>(threadCount));

  if (threadCount > 1U && !cfg.reusePort) {
    if (cfg.port != 0 && !Socket{Socket::Type::StreamNonBlock}.tryBind(cfg.reusePort, cfg.port)) {
      // User wants to ensure that the given port will be exclusively used by this MultiHttpServer.
      // We need reusePort to be enabled for multiple threads to bind to the same port, but we can
      // verify that no other process is using the port by attempting to bind once here.
      // If the port is already in use, this will throw.
      ThrowSystemError("bind failed on this port - already in use");
      // immediately close the socket again to free the port for the actual servers below.
    }

    cfg.reusePort = true;  // enforce reusePort for multi-threaded servers
    log::debug("MultiHttpServer: Enabling reusePort for multi-threaded server");
  }

  cfg.nbThreads = 1;  // will be applied for each SingleHttpServer.
  auto& firstServer = _servers.emplace_back(std::move(cfg), std::move(router));

  firstServer._lifecycleTracker = lifecycleTrackerPtr();
}

#ifdef AERONET_ENABLE_GLAZE
MultiHttpServer::MultiHttpServer(const std::filesystem::path& configPath) {
  auto config = detail::ParseConfigFile(configPath);
  *this = MultiHttpServer(std::move(config.server), Router(std::move(config.router)));
}

MultiHttpServer::MultiHttpServer(const std::filesystem::path& configPath, Router router) {
  auto config = detail::ParseConfigFile(configPath);
  *this = MultiHttpServer(std::move(config.server), std::move(router));
}

std::string MultiHttpServer::dumpConfig(ConfigFormat format) const {
  if (empty()) {
    throw std::logic_error("Cannot dump config from an empty MultiHttpServer");
  }
  TopLevelConfig config{.server = _servers[0]._ctx.config, .router = _servers[0]._ctx.router.config()};
  config.server.nbThreads = static_cast<std::uint16_t>(nbThreads());
  return detail::SerializeConfig(config, format);
}

void MultiHttpServer::saveConfig(const std::filesystem::path& filePath) const {
  if (empty()) {
    throw std::logic_error("Cannot save config from an empty MultiHttpServer");
  }
  detail::WriteConfigFile(filePath, dumpConfig(detail::DetectFormat(filePath)));
}
#endif

MultiHttpServer::MultiHttpServer(const MultiHttpServer& other) {
  // A copy gets a fresh ControlBlock (default member initializer): it must not share lifecycle state with the source
  // (see class comment).
  if (other.isRunning()) {
    throw std::logic_error("Cannot copy-construct a running HttpServer");
  }

  _servers.reserve(other._servers.capacity());
  std::ranges::for_each(other._servers, [this](const auto& server) {
    _servers.emplace_back(server)._lifecycleTracker = lifecycleTrackerPtr();
  });
}

MultiHttpServer::MultiHttpServer(MultiHttpServer&& other) noexcept
    : _control(std::move(other._control)),
      _servers(std::move(other._servers)),
      _probeServer(std::move(other._probeServer)),
      _internalHandle(std::move(other._internalHandle)),
      _lastHandleState(std::move(other._lastHandleState)) {
  // No need to point the servers' _lifecycleTracker to this instance: they keep the same ControlBlock, moved along with
  // them. Rewriting it would also race with the worker threads of a running server, which read it.
}

MultiHttpServer& MultiHttpServer::operator=(MultiHttpServer&& other) noexcept {
  if (this != &other) [[likely]] {
    // Ensure we are not leaking running threads; stop existing group first.
    stop();

    _control = std::move(other._control);
    _servers = std::move(other._servers);
    _probeServer = std::move(other._probeServer);
    _internalHandle = std::move(other._internalHandle);
    _lastHandleState = std::move(other._lastHandleState);
    // Servers' _lifecycleTracker unchanged, see the move constructor.
  }
  return *this;
}

MultiHttpServer& MultiHttpServer::operator=(const MultiHttpServer& other) {
  if (this != &other) {
    if (other.isRunning()) {
      throw std::logic_error("Cannot copy-assign a running HttpServer");
    }

    stop();

    MultiHttpServer copy(other);
    using std::swap;
    swap(*this, copy);
  }
  return *this;
}

MultiHttpServer::~MultiHttpServer() {
  // Waits for a live handle to complete: it can then no longer stop the servers (see HandleState::stopServers()).
  stop();
}

RouterUpdateProxy MultiHttpServer::router() {
  if (empty()) {
    throw std::logic_error("Cannot access router proxy on an empty HttpServer");
  }
  return {[](void* pServer, std::function<void(Router&)> updater) {
            static_cast<MultiHttpServer*>(pServer)->postRouterUpdate(std::move(updater));
          },
          this};
}

std::string MultiHttpServer::AggregatedStats::json_str() const {
  std::string out;
#ifdef AERONET_ENABLE_OPENSSL
  out.reserve(768UL * per.size());
#else
  out.reserve(256UL * per.size());
#endif
  out.push_back('[');
  for (const auto& st : per) {
    if (out.size() > 1UL) {
      out.push_back(',');
    }
    out.append(st.json_str());
  }
  out.push_back(']');
  return out;
}

void MultiHttpServer::setParserErrorCallback(SingleHttpServer::ParserErrorCallback cb) {
  canSetCallbacks();
  _servers.front().setParserErrorCallback(std::move(cb));
}

void MultiHttpServer::setMetricsCallback(SingleHttpServer::MetricsCallback cb) {
  canSetCallbacks();
  _servers.front().setMetricsCallback(std::move(cb));
}

void MultiHttpServer::setExpectationHandler(SingleHttpServer::ExpectationHandler handler) {
  canSetCallbacks();
  _servers.front().setExpectationHandler(std::move(handler));
}

void MultiHttpServer::setMiddlewareMetricsCallback(MiddlewareMetricsCallback cb) {
  canSetCallbacks();
  _servers.front().setMiddlewareMetricsCallback(std::move(cb));
}

#ifdef AERONET_ENABLE_OPENSSL
void MultiHttpServer::setTlsHandshakeCallback(TlsHandshakeCallback cb) {
  canSetCallbacks();
  _servers.front().setTlsHandshakeCallback(std::move(cb));
}
#endif

void MultiHttpServer::run() { runBlocking({}, ""); }

void MultiHttpServer::runUntil(const std::function<bool()>& predicate) {
  runBlocking(std::function<bool()>{predicate}, "runUntil");
}

void MultiHttpServer::stop() noexcept {
  if (!_control) {
    return;  // moved-from
  }
  AsyncHandle internalHandle;
  std::shared_ptr<HandleState> lastHandleState;
  {
    // Serialized with startDetachedInternal(), which rebuilds the servers and the handle state.
    std::scoped_lock startLock(_control->startMutex);
    if (_servers.empty()) {
      return;
    }
    _control->stopRequested.store(true, std::memory_order_relaxed);
    _control->lifecycleTracker.notifyStopRequested();

    log::debug("HttpServer stopping (instances={})", _servers.size());
    std::ranges::for_each(_servers, [](SingleHttpServer& server) { server.stop(); });
    if (_probeServer) {
      _probeServer->stop();
    }

    // From a handler, the calling thread is one of the event loops to join: it can neither join itself nor wait for the
    // group to be joined (run() joins it too). The stop is requested: its event loop exits once the handler returns,
    // and the threads are joined by run(), or by a later stop() from another thread, or by the destructor.
    if (std::ranges::any_of(_servers,
                            [](const SingleHttpServer& server) { return server._ctx.lifecycle.isEventLoopThread(); })) {
      return;
    }

    internalHandle = std::move(_internalHandle);
    lastHandleState = _lastHandleState.lock();
  }

  // Stop internal handle if start() was used (non-blocking API)
  if (internalHandle._active) {
    internalHandle.stop();
  }

  if (lastHandleState) {
    lastHandleState->wait();
  }
  log::info("HttpServer stopped");
}

void MultiHttpServer::start() {
  AsyncHandle handle = startDetached();
  std::scoped_lock startLock(_control->startMutex);
  _internalHandle = std::move(handle);
}

bool MultiHttpServer::isRunning() const {
  if (!_control) {
    return false;  // moved-from
  }
  std::scoped_lock startLock(_control->startMutex);
  return isRunningLocked();
}

MultiHttpServer::AsyncHandle MultiHttpServer::startDetached() {
  return startDetachedInternal([] { return false; }, {});
}

MultiHttpServer::AsyncHandle MultiHttpServer::startDetachedAndStopWhen(std::function<bool()> predicate) {
  return startDetachedInternal(std::move(predicate), {});
}

MultiHttpServer::AsyncHandle MultiHttpServer::startDetachedWithStopToken(const std::stop_token& token) {
  if (!token.stop_possible()) {
    return startDetachedInternal([] { return false; }, {});
  }
  return startDetachedInternal([tokenCopy = token] { return tokenCopy.stop_requested(); }, token);
}

void MultiHttpServer::beginDrain(std::chrono::milliseconds maxWait) noexcept {
  if (_servers.empty()) {
    return;
  }
  // Serialized with startDetachedInternal(), which launches the workers one after the other: otherwise, a drain
  // requested while run() / start() is still launching them would skip the ones not launched yet (still Idle), which
  // would then never drain (and run() would never return).
  std::scoped_lock startLock(_control->startMutex);
  std::ranges::for_each(_servers, [maxWait](SingleHttpServer& server) { server.beginDrain(maxWait); });
}

bool MultiHttpServer::isDraining() const {
  return std::ranges::any_of(_servers, [](const SingleHttpServer& server) { return server.isDraining(); });
}

void MultiHttpServer::postConfigUpdate(const std::function<void(HttpServerConfig&)>& updater) {
  if (empty()) {
    throw std::logic_error("Cannot post a config update on an empty HttpServer");
  }
  std::ranges::for_each(_servers, [&updater](SingleHttpServer& server) { server.postConfigUpdate(updater); });
}

void MultiHttpServer::postRouterUpdate(std::function<void(Router&)> updater) {
  if (empty()) {
    throw std::logic_error("Cannot post a router update on an empty HttpServer");
  }
  auto sharedUpdater = std::make_shared<std::function<void(Router&)>>(std::move(updater));
  for (auto& server : _servers) {
    server.postRouterUpdate([sharedUpdater](Router& router) { (*sharedUpdater)(router); });
  }
}

void MultiHttpServer::canSetCallbacks() const {
  if (isRunning()) {
    // Only disallow mutations while the server farm is actively running
    throw std::logic_error("Cannot mutate configuration while running (stop() first)");
  }
  if (_servers.empty()) {
    throw std::logic_error("Cannot set callbacks on an empty HttpServer");
  }
}

void MultiHttpServer::ensureNextServersBuilt() {
  if (_servers.empty()) {
    throw std::logic_error("Cannot rebuild servers on an empty HttpServer");
  }

  auto& firstServer = _servers.front();

  // On restart, bind the first server before copying it so every worker gets a fresh listener and event loop. Do this
  // on the controller thread before launching workers to avoid concurrent listener initialization.
  if (_servers.size() > 1U) {
    firstServer.closeListener();
    firstServer.initListener();
  }

  firstServer.applyPendingUpdates();

#ifdef AERONET_ENABLE_OPENSSL
  // Set up shared session ticket key store on firstServer BEFORE duplication.
  // This ensures all copied servers will have the shared store when their TLS contexts are built.
  const TLSConfig& tlsConfig = firstServer._ctx.config.tls;
  if (tlsConfig.sessionTickets.enabled && !firstServer._ctx.tls.sharedTicketKeyStore()) {
    auto sharedTicketKeyStore = std::make_shared<TlsTicketKeyStore>(
        ClampToMilliseconds(tlsConfig.sessionTickets.lifetime), tlsConfig.sessionTickets.maxKeys);
    if (!tlsConfig.sessionTicketKeys().empty()) {
      sharedTicketKeyStore->loadStaticKeys(tlsConfig.sessionTicketKeys());
    }
    firstServer._ctx.tls.shareTicketKeyStore(std::move(sharedTicketKeyStore));
    // Rebuilds its TLS context, that its constructor created with a key store of its own.
    firstServer._ctx.tls.initContext();
  }
#endif

  const auto targetCount = _servers.capacity();

  _servers.resize(1UL);

#ifdef AERONET_MACOS
  // macOS SO_REUSEPORT does not load balance loopback traffic - the kernel routes
  // all connections to the most recently bound socket. Instead, share a single
  // listen fd across all threads; each thread registers EVFILT_READ on the fd in
  // its own kqueue. The kernel serialises accept() so only one thread wakes per
  // connection, providing natural thundering-herd-free distribution.
  const NativeHandle sharedListenFd = firstServer._listenSocket.fd();
#else
  // Linux: each copy creates its own socket+bind via SO_REUSEPORT for true
  // kernel-level load balancing with zero contention on accept().
  const NativeHandle sharedListenFd = kInvalidHandle;
#endif
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // One thread pool for the deferred work of all the event loops, kept by the first server across the restarts.
  firstServer._ctx.ensureThreadPool();
#endif
  while (_servers.size() < targetCount) {
    auto& nextServer = _servers.emplace_back(firstServer, sharedListenFd);
    nextServer._lifecycleTracker = lifecycleTrackerPtr();
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    nextServer._ctx.threadPool = firstServer._ctx.threadPool;
#endif
  }

  // (Re)build the dedicated probe listener and its ProbeState when builtinProbes.dedicatedPort is configured.
  // Called from ensureNextServersBuilt() once the worker event loops (and their resolved port) exist.
  buildProbeServerIfEnabled();
}

void MultiHttpServer::buildProbeServerIfEnabled() {
  // Drop any listener from a previous run cycle before (re)building. Resetting it also releases the previous
  // ProbeState, which is owned by the route-handler lambdas captured in the listener's router (nowhere else).
  _probeServer.reset();

  const BuiltinProbesConfig& probesCfg = _servers.front()._ctx.config.builtinProbes;
  if (!probesCfg.enabled || probesCfg.dedicatedPort == 0) {
    return;  // Inline probes (or no probes): nothing dedicated to build.
  }

  // The workers' listening port is already resolved (bound at construction), even if it was ephemeral (0) in the
  // user config. A dedicated probe listener sharing that port would be meaningless (and unbindable).
  const uint16_t appPort = _servers.front().port();
  if (probesCfg.dedicatedPort == appPort) {
    throw std::invalid_argument("builtinProbes.dedicatedPort must differ from the server listening port");
  }

  // Build the aggregated worker view captured by the probe route handlers.
  auto probeState = std::make_shared<ProbeState>();
  probeState->livenessThresholdNs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(probesCfg.livenessStaleThreshold).count();
  probeState->workers.reserve(_servers.size());
  for (SingleHttpServer& server : _servers) {
    probeState->workers.push_back(&server._ctx.lifecycle);
  }

  // A minimal, plaintext HTTP/1.1 listener dedicated to the probe endpoints. We start from a default config (no TLS,
  // no HTTPS redirect, builtin probes disabled) so nothing on this port can block or redirect a Kubernetes httpGet
  // probe, then trim it to the bare minimum: it sees roughly one request per second, runs no application handlers and
  // only ever emits three tiny fixed responses. Every knob below shrinks its idle memory / CPU footprint without
  // hurting probe responsiveness - an incoming connection always wakes the poll immediately, whatever pollInterval is.
  HttpServerConfig probeCfg;
  probeCfg.port = probesCfg.dedicatedPort;
  probeCfg.nbThreads = 1;
  probeCfg.enableKeepAlive = false;    // probes are single-shot; never hold an idle connection open
  probeCfg.maxCachedConnections = 1U;  // one recycled ConnectionState is plenty (requests never overlap)
  probeCfg.maxAcceptBatchSize = 4U;    // a prober never opens a burst of connections
  probeCfg.maxHeaderBytes = 512U;      // a probe request is a few hundred bytes at most (floor is 128)
  probeCfg.maxBodyBytes = 128U;        // probes carry tiny bodies; bound anything unexpected sent to this port
  probeCfg.pollInterval = std::chrono::seconds{2};  // almost always idle: block in poll for seconds, not ms
  probeCfg.pollIntervalMaxFactor = 4.0F;            // back off up to ~8s between wakeups while idle
  probeCfg.builtinProbes.enabled = false;

  _probeServer = std::make_unique<SingleHttpServer>(std::move(probeCfg));
  SingleHttpServer& probeServer = *_probeServer;

  // Register the three probe routes reading the aggregated worker view (mirrors the inline probe responses).
  probeServer._ctx.router.setPath(
      http::Method::GET, probesCfg.livenessPath(), [probeState](const HttpRequestView& req) {
        const bool live = probeState->live();
        return req.makeResponse(live ? http::StatusCodeOK : http::StatusCodeServiceUnavailable,
                                live ? "OK" : "Unhealthy");
      });
  probeServer._ctx.router.setPath(
      http::Method::GET, probesCfg.readinessPath(), [probeState](const HttpRequestView& req) {
        const bool ready = probeState->ready();
        return req.makeResponse(ready ? http::StatusCodeOK : http::StatusCodeServiceUnavailable,
                                ready ? "OK" : "Not Ready");
      });
  probeServer._ctx.router.setPath(http::Method::GET, probesCfg.startupPath(), [probeState](const HttpRequestView& req) {
    const bool started = probeState->started();
    return req.makeResponse(started ? http::StatusCodeOK : http::StatusCodeServiceUnavailable,
                            started ? "OK" : "Starting");
  });

  log::debug("HttpServer dedicated probe listener bound on port :{}", probeServer.port());
}

vector<SingleHttpServer*> MultiHttpServer::collectServerPointers() {
  // Every background-thread server: the workers plus, when configured, the dedicated probe listener.
  vector<SingleHttpServer*> serverPtrs;
  serverPtrs.reserve(_servers.size() + (_probeServer ? 1U : 0U));
  std::ranges::transform(_servers, std::back_inserter(serverPtrs), [](SingleHttpServer& server) { return &server; });
  if (_probeServer) {
    serverPtrs.push_back(_probeServer.get());
  }
  return serverPtrs;
}

void MultiHttpServer::runBlocking(std::function<bool()> predicate, std::string_view modeLabel) {
  // Use a local AsyncHandle to manage the servers.
  // We do NOT store it in _internalHandle to avoid race conditions with stop().
  // stop() will signal _control->stopRequested and wait for us via _lastHandleState.
  AsyncHandle handle = startDetachedInternal(std::move(predicate), {});

  // The workers are counted from their launch (see ServerLifecycleTracker), so this also returns when they all stopped
  // before we got here (e.g. drained right after startup), or failed to start.
  _control->lifecycleTracker.waitUntilAllStopped(_control->stopRequested);

  log::info("HttpServer {}{}stopped", modeLabel, modeLabel.empty() ? "" : " ");

  // handle goes out of scope here, stopping and joining all threads.
}

MultiHttpServer::AsyncHandle MultiHttpServer::startDetachedInternal(std::function<bool()> extraStopCondition,
                                                                    const std::stop_token& externalStopToken) {
  if (!_control) {
    throw std::logic_error("Cannot start an empty HttpServer");  // moved-from
  }

  // Held until every worker is launched, see ControlBlock::startMutex.
  std::scoped_lock startLock(_control->startMutex);

  if (_servers.empty()) {
    throw std::logic_error("Cannot start an empty HttpServer");
  }
  if (isRunningLocked()) {
    throw std::logic_error("HttpServer already started");
  }

  _control->lifecycleTracker.clear();

  // Create the remaining servers.
  ensureNextServersBuilt();

  _control->stopRequested.store(false, std::memory_order_relaxed);

  log::debug("HttpServer starting with {} thread(s) on port :{}", _servers.size(), port());

  if (!extraStopCondition) {
    extraStopCondition = [] { return false; };
  }

  auto serverPtrs = collectServerPointers();

  vector<SingleHttpServer::AsyncHandle> serverHandles;
  serverHandles.reserve(serverPtrs.size());

  auto control = _control;

  // Per-start shared state, stopping every server of the group.
  auto state = std::make_shared<HandleState>();
  state->servers = std::move(serverPtrs);
  _lastHandleState = state;

  std::shared_ptr<void> externalStopBinding;
  if (externalStopToken.stop_possible()) {
    auto stopAction = [control, state] {
      const bool alreadySet = control->stopRequested.exchange(true, std::memory_order_acq_rel);
      if (!alreadySet) {
        state->stopServers();
      }
      control->lifecycleTracker.notifyStopRequested();
    };
    externalStopBinding =
        std::make_shared<std::stop_callback<decltype(stopAction)>>(externalStopToken, std::move(stopAction));
  }

  // Each worker/probe thread stops when the shared flag is set, or when the caller's extra stop condition fires
  // (in which case it also latches the shared flag and stops the whole group).
  auto makeStopPredicate = [this, &extraStopCondition, &state, &control] {
    std::atomic<bool>* stopRequested = &_control->stopRequested;
    auto threadExtraStop = extraStopCondition;
    return [stopRequested, threadExtraStop, state, control] {
      if (stopRequested->load(std::memory_order_relaxed)) {
        return true;
      }
      if (threadExtraStop()) {
        const bool alreadySet = stopRequested->exchange(true, std::memory_order_acq_rel);
        if (!alreadySet) {
          state->stopServers();
          control->lifecycleTracker.notifyStopRequested();
        }
        return true;
      }
      return false;
    };
  };

  // Launch threads (each captures a stable pointer to its SingleHttpServer). The dedicated probe listener, when
  // present, is the last entry and runs on its own thread, so its availability is never affected by worker load.
  for (SingleHttpServer* server : state->servers) {
    serverHandles.push_back(server->startDetachedAndStopWhen(makeStopPredicate()));
  }
  log::info("HttpServer started with {} thread(s) on port :{}", _servers.size(), port());

  // Move threads into the handle - this clears _threads so isRunning() will return false
  // but the handle owns the threads now.
  // Share the ControlBlock so both MultiHttpServer and AsyncHandle can control stopping.
  return {std::move(serverHandles), _control, std::move(state), std::move(externalStopBinding)};
}

MultiHttpServer::AggregatedStats MultiHttpServer::stats() const {
  AggregatedStats agg;
  agg.per.reserve(_servers.size());
  for (const auto& server : _servers) {
    auto st = server.stats();
    agg.total.totalBytesQueued += st.totalBytesQueued;
    agg.total.totalBytesWrittenImmediate += st.totalBytesWrittenImmediate;
    agg.total.totalBytesWrittenFlush += st.totalBytesWrittenFlush;
    agg.total.deferredWriteEvents += st.deferredWriteEvents;
    agg.total.flushCycles += st.flushCycles;
    agg.total.epollModFailures += st.epollModFailures;
    agg.total.maxConnectionOutboundBuffer =
        std::max(agg.total.maxConnectionOutboundBuffer, st.maxConnectionOutboundBuffer);
    agg.total.totalRequestsServed += st.totalRequestsServed;
    agg.total.zerocopySends += st.zerocopySends;
    agg.total.zerocopyBytes += st.zerocopyBytes;
    agg.total.zerocopyCompletedSends += st.zerocopyCompletedSends;
    agg.total.zerocopyCopiedSends += st.zerocopyCopiedSends;
    agg.total.zerocopyNoBufferSpaceFallbacks += st.zerocopyNoBufferSpaceFallbacks;
    agg.total.zerocopyRetainLimitFallbacks += st.zerocopyRetainLimitFallbacks;
    agg.total.zerocopyResetConnections += st.zerocopyResetConnections;
#ifdef AERONET_ENABLE_OPENSSL
    agg.total.ktlsSendEnabledConnections += st.ktlsSendEnabledConnections;
    agg.total.ktlsSendEnableFallbacks += st.ktlsSendEnableFallbacks;
    agg.total.ktlsSendForcedShutdowns += st.ktlsSendForcedShutdowns;
    agg.total.ktlsSendBytes += st.ktlsSendBytes;
    agg.total.tlsHandshakesSucceeded += st.tlsHandshakesSucceeded;
    agg.total.tlsClientCertPresent += st.tlsClientCertPresent;
    agg.total.tlsAlpnStrictMismatches += st.tlsAlpnStrictMismatches;
    agg.total.tlsHandshakesFull += st.tlsHandshakesFull;
    agg.total.tlsHandshakesResumed += st.tlsHandshakesResumed;
    agg.total.tlsHandshakesFailed += st.tlsHandshakesFailed;
    agg.total.tlsHandshakesRejectedConcurrency += st.tlsHandshakesRejectedConcurrency;
    agg.total.tlsHandshakesRejectedRateLimit += st.tlsHandshakesRejectedRateLimit;
    for (const auto& [key, value] : st.tlsAlpnDistribution) {
      auto it = std::ranges::find(agg.total.tlsAlpnDistribution, key, &std::pair<std::string, uint64_t>::first);
      if (it != agg.total.tlsAlpnDistribution.end()) {
        it->second += value;
      } else {
        agg.total.tlsAlpnDistribution.emplace_back(key, value);
      }
    }
    for (const auto& [key, value] : st.tlsHandshakeFailureReasons) {
      auto it = std::ranges::find(agg.total.tlsHandshakeFailureReasons, key, &std::pair<std::string, uint64_t>::first);
      if (it != agg.total.tlsHandshakeFailureReasons.end()) {
        it->second += value;
      } else {
        agg.total.tlsHandshakeFailureReasons.emplace_back(key, value);
      }
    }
    for (const auto& [key, value] : st.tlsVersionCounts) {
      auto it = std::ranges::find(agg.total.tlsVersionCounts, key, &std::pair<std::string, uint64_t>::first);
      if (it != agg.total.tlsVersionCounts.end()) {
        it->second += value;
      } else {
        agg.total.tlsVersionCounts.emplace_back(key, value);
      }
    }
    for (const auto& [key, value] : st.tlsCipherCounts) {
      auto it = std::ranges::find(agg.total.tlsCipherCounts, key, &std::pair<std::string, uint64_t>::first);
      if (it != agg.total.tlsCipherCounts.end()) {
        it->second += value;
      } else {
        agg.total.tlsCipherCounts.emplace_back(key, value);
      }
    }
    agg.total.tlsHandshakeDurationCount += st.tlsHandshakeDurationCount;
    agg.total.tlsHandshakeDurationTotalNs += st.tlsHandshakeDurationTotalNs;
    agg.total.tlsHandshakeDurationMaxNs = std::max(agg.total.tlsHandshakeDurationMaxNs, st.tlsHandshakeDurationMaxNs);
    agg.total.tlsIdleBufferReleases += st.tlsIdleBufferReleases;
#endif
    agg.per.push_back(std::move(st));
  }
  log::trace("Aggregated stats across {} server instance(s)", agg.per.size());
  return agg;
}

}  // namespace aeronet
