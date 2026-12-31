#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/async-await-state.hpp"
#include "aeronet/async-handler-state.hpp"
#include "aeronet/async-resume-poster.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/internal/http1-pipeline.hpp"
#include "aeronet/internal/protocol-dispatch.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/log.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-task.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/thread-pool-task.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/fixedcapacityvector.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#endif

namespace aeronet {

void AsyncHandlerTask::start(RequestTask<HttpResponse> requestTask, SharedAsyncRequestHandler handler,
                             const CorsPolicy* pRouteCorsPolicy, std::span<const ResponseMiddleware> responseMiddleware,
                             AsyncResumePoster resumePoster, ThreadPool& threadPool) {
  assert(requestTask.valid());
  handlerKeepAlive = std::move(handler);
  coroutine = std::move(requestTask);
  pCorsPolicy = pRouteCorsPolicy;
  pResponseMiddleware = responseMiddleware.data();
  responseMiddlewareCount = static_cast<uint32_t>(responseMiddleware.size());
  await = AsyncAwaitState{.resumePoster = resumePoster, .pThreadPool = &threadPool};
  routeMayHaveChanged = false;
}

bool AsyncHandlerTask::run() {
  while (!coroutine.done()) {
    await.reason = AsyncAwaitState::Reason::None;
    coroutine.resume();
    if (await.reason != AsyncAwaitState::Reason::None) {
      // Suspended by an awaitable of the request: the event loop resumes it once its body or its deferred work is
      // ready.
      return false;
    }
    // Completed, or suspended by an awaitable that does not need the event loop: resumed right away.
  }
  return true;
}

HttpResponse AsyncHandlerTask::takeResponse(const HttpRequestView& request) {
  assert(coroutine.done());
  HttpResponse response = internal::HttpResponseAccess::MakeUnallocated();
  try {
    // Already completed: returns its result, or rethrows its exception.
    response = coroutine.runSynchronously();
  } catch (const std::exception& ex) {
    log::error("Exception in async path handler for path {}: {}", LogEscaped(request.path()), LogEscaped(ex.what()));
    response = request.makeResponse(http::StatusCodeInternalServerError);
  } catch (...) {
    log::error("Unknown exception in async path handler for path {}", LogEscaped(request.path()));
    response = request.makeResponse(http::StatusCodeInternalServerError);
  }
  reset();
  return response;
}

const CorsPolicy* AsyncHandlerTask::applyResponseMiddleware(const RequestPipeline& pipeline,
                                                            const HttpRequestView& request,
                                                            HttpResponse& response) const {
  std::span<const ResponseMiddleware> middleware(pResponseMiddleware, responseMiddlewareCount);
  const CorsPolicy* pRouteCorsPolicy = pCorsPolicy;
  if (routeMayHaveChanged) {
    const Router::RoutingResult routingResult = pipeline.router().match(request.method(), request.path());
    middleware = routingResult.postMiddlewareRange();
    pRouteCorsPolicy = routingResult.corsPolicy();
  }
  pipeline.applyResponseMiddleware(request, response, middleware, false);
  return pRouteCorsPolicy;
}

namespace internal {

bool Http1Pipeline::PauseReadingDuringAsyncHandler(ConnectionState& state) noexcept {
  const AsyncHandlerState* asyncState = state.pAsyncHandlerState();
  if (asyncState == nullptr || !asyncState->holdsInput()) {
    return false;
  }
  // The input buffer holds the body (and the bytes) of the request of the async handler: it must neither grow nor move
  // until it completes. The next bytes are left in the socket (which also bounds them) and read once it completed,
  // see SingleHttpServer::resumeInputAfterAsyncHandler().
  state.readPaused = true;
  return true;
}

bool Http1Pipeline::dispatchAsyncHandler(ConnectionIt cnxIt, const Router::RoutingResult& routingResult, bool bodyReady,
                                         bool isChunked, bool found100Continue, std::size_t consumedBytes) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request();
  const CorsPolicy* pCorsPolicy = routingResult.corsPolicy();
  const std::span<const ResponseMiddleware> responseMiddleware = routingResult.postMiddlewareRange();
  auto [handler, pThreadPool] = ctx.asyncRoute(routingResult);
  RequestTask<HttpResponse> requestTask = RequestPipeline::CallAsyncHandler(*handler, request);

  if (!requestTask.valid()) {
    HttpResponse resp(http::StatusCodeInternalServerError, "Async handler inactive");
    ctx.requestPipeline().applyResponseMiddleware(request, resp, responseMiddleware, false);
    // Answered before its body is received: the connection closes, the rest of the body not being read.
    finalizeAndSendResponse(cnxIt, std::move(resp), pCorsPolicy, !bodyReady);
    return false;
  }

  AsyncHandlerState& asyncState = state.ensureAsyncState(ctx.connections.asyncHandlerStatePool());

  asyncState.task.start(std::move(requestTask), std::move(handler), pCorsPolicy, responseMiddleware,
                        ctx.asyncResumePoster(cnxIt->fd(), state.generation), *pThreadPool);
  asyncState.task.await.needsBody = !bodyReady;
  asyncState.bodyReceived = bodyReady;
  asyncState.active = true;
  asyncState.isChunked = isChunked;
  asyncState.maxBodyBytes = routingResult.pathConfig().maxBodyBytes;
  asyncState.pendingResponse = internal::HttpResponseAccess::MakeUnallocated();
  state.pendingRequest.continueExpected = found100Continue && !bodyReady;

  // Keep header storage stable while async work runs so header string_views stay valid
  request.pinHeadStorage(asyncState.headBuffer);
  asyncState.task.bind(request);

  resumeAsyncHandler(cnxIt);
  if (asyncState.active) {
    // Completes later, erasing the request then. The router may be updated meanwhile.
    asyncState.consumedBytes = bodyReady ? consumedBytes : 0;
    asyncState.task.routeMayHaveChanged = true;
  }

  return true;
}

void Http1Pipeline::resumeAsyncHandler(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  AsyncHandlerState& asyncHandlerState = state.asyncHandlerState();
  if (!asyncHandlerState.active || !asyncHandlerState.task.coroutine.valid()) {
    return;
  }

  if (asyncHandlerState.bodyReceived && asyncHandlerState.task.await.needsBody &&
      !finishAsyncBody(cnxIt, asyncHandlerState)) {
    return;
  }

  if (asyncHandlerState.task.run()) {
    onAsyncHandlerCompleted(cnxIt);
  } else if (state.pendingRequest.continueExpected &&
             asyncHandlerState.task.await.reason == AsyncAwaitState::Reason::WaitingForBody) {
    state.pendingRequest.continueExpected = false;
    queue100Continue(cnxIt);
  } else if (RawChars& sharedBody = _pCtx->sharedBuffers.decompressedBody;
             state.request()._body.data() == sharedBody.data() && !sharedBody.empty()) {
    // Suspended with its decompressed body at the start of the shared buffer, followed by its updated Content-Length
    // (hence not empty, even for an empty body), that the next compressed request of any connection would overwrite.
    // Its connection takes the buffer over: the bytes do not move, so the views of the handler stay valid, even if its
    // deferred work is already reading them. The shared buffer gets the previous capacity of the connection, grown
    // again by the next compressed request: as fast as copying the body out (DeferredGzipPost in
    // http1-pipeline_bench.cpp), and a suspended handler holds its body either way. Once the input of the connection is
    // served, a large one is halved (see ConnectionIo::releaseServedInBuffer()), the others are shrunk by
    // reclaimMemoryFromOversizedBuffers().
    assert(state.pendingRequest.trailerLen == 0);  // the buffer of the connection holds nothing of this request
    sharedBody.swap(state.bodyAndTrailersBuffer);
  }

  if (asyncHandlerState.active) {
    // It may have just started waiting for its body, or stopped: the timers of its client follow. They restart now, the
    // client not being responsible for the time spent by the deferred work. Not while output waits for the socket (its
    // 100 Continue, or the responses to the requests pipelined before it), which stops the reading: once it is written,
    // from the serving of the input (see handleAsyncBodyProgress()), as after Http1Pipeline::processRequests(). The
    // output only batched while the input is served (see ConnectionIo::batchOutputOf()) does not wait for the socket:
    // processRequests() writes it, and suspends them only if it then waits.
    state.lastActivity = std::chrono::steady_clock::now();
    _pCtx->maintenance.refreshKeepAliveDeadline(cnxIt);
    _pCtx->maintenance.trackBodyReception(state, asyncHandlerState.isWorking());
    if (state.waitingWritable && state.hasPendingOutputOrFile()) {
      _pCtx->maintenance.suspendReadTimers(state);
      // As in processRequests(): the input left behind (at least the head of the request) is served again once the
      // output drained, whatever drained it (a writable event, or a flush retried by the maintenance sweep).
      (void)state.stopReadingIfOutputBlocked();
    }
  }
}

bool Http1Pipeline::finishAsyncBody(ConnectionIt cnxIt, AsyncHandlerState& async) {
  // The request is modified below: never while deferred work may read it.
  assert(!async.task.isAwaitingCallback());
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  HttpRequestView& request = state.request();
  if (!async.isChunked) {
    // The request starts the input buffer, where its body is received.
    const std::size_t headSize = request.headSpanSize();
    request._body = {state.inBuffer.data() + headSize, async.consumedBytes - headSize};
  }
  const bool finished = async.isChunked ? finishDeferredChunkedBody(cnxIt) : maybeDecompressRequestBody(cnxIt, true);
  if (!finished) {
    AbandonAsyncHandler(async);
    return false;
  }
  state.installAggregatedBodyBridge();
  async.task.await.needsBody = false;
  return true;
}

void Http1Pipeline::AbandonAsyncHandler(AsyncHandlerState& async) noexcept {
  if (async.task.isAwaitingCallback()) {
    // The deferred work may still use the coroutine frame and the request: they are released when it completes.
    async.active = false;
    async.pendingResponse = internal::HttpResponseAccess::MakeUnallocated();
  } else {
    async.clear();
  }
}

void Http1Pipeline::handleAsyncBodyProgress(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  AsyncHandlerState& async = state.asyncHandlerState();
  assert(async.active);

  if (!async.bodyReceived) {
    std::size_t consumedBytes = 0;
    // The request starts the input buffer, where its body is received.
    static constexpr bool kDeferBody = true;
    const BodyDecodeStatus status =
        decodeBodyIfReady(cnxIt, state.inBuffer, async.isChunked, async.maxBodyBytes, consumedBytes, kDeferBody);
    if (status == BodyDecodeStatus::Error) {
      AbandonAsyncHandler(async);
      return;
    }
    if (status == BodyDecodeStatus::NeedMore) {
      // The rest of the body is awaited: its read timer runs from the last activity, as for a synchronous handler (see
      // Http1Pipeline::serveRequests()), also when it was suspended by output waiting for the socket (see
      // ConnectionMaintenance::suspendReadTimers()), now written. Not while the deferred work of the handler runs,
      // needing nothing from its client.
      _pCtx->maintenance.trackBodyReception(state, async.isWorking());
      return;
    }

    async.bodyReceived = true;
    async.consumedBytes = consumedBytes;
    _pCtx->maintenance.trackBodyReception(state, true);

    // resumeAsyncHandler() makes the body readable: not while deferred work may read the request, and not at all once
    // the handler answered.
    if (async.task.await.reason == AsyncAwaitState::Reason::WaitingForBody) {
      resumeAsyncHandler(cnxIt);
      return;
    }
  }

  if (!async.pendingResponse.empty()) {
    tryFlushPendingAsyncResponse(cnxIt);
  }
}

void Http1Pipeline::onAsyncHandlerCompleted(ConnectionIt cnxIt) {
  ConnectionState& state = _pCtx->connections.connectionState(cnxIt);
  AsyncHandlerState& async = state.asyncHandlerState();
  async.pendingResponse = async.task.takeResponse(state.request());
  if (async.bodyReceived) {
    tryFlushPendingAsyncResponse(cnxIt);
  } else if (state.pendingRequest.continueExpected) {
    // Its client may wait for 100 Continue, not sent as the handler did not wait for the body: it is answered right
    // away, the connection closing since its body may still come (RFC 9110 §10.1.1).
    tryFlushPendingAsyncResponse(cnxIt, true);
  }
  // Otherwise, the request is answered once the rest of its body is received (and drained).
}

void Http1Pipeline::tryFlushPendingAsyncResponse(ConnectionIt cnxIt, bool close) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  AsyncHandlerState& async = state.asyncHandlerState();

  assert(close || async.bodyReceived);
  assert(!async.pendingResponse.empty());
  // Answered: its response middleware must not expect a body that will never be readable.
  async.task.await.needsBody = false;

  const CorsPolicy* pCorsPolicy =
      async.task.applyResponseMiddleware(ctx.requestPipeline(), state.request(), async.pendingResponse);
  finalizeAndSendResponse(cnxIt, std::move(async.pendingResponse), pCorsPolicy, close);
  state.inBuffer.erase_front(async.consumedBytes);
  async.clear();
  state.lastActivity = std::chrono::steady_clock::now();
  ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
}

}  // namespace internal

void SingleHttpServer::resumeInputAfterAsyncHandler(NativeHandle fd) {
  internal::ConnectionStorage& connections = _ctx.connections;
  auto cnxIt = connections.iterator(fd);
  ConnectionState* pState = connections.pConnectionState(cnxIt);
  // Serve the requests pipelined behind the completed one: they were already read, no event will report them.
  if (!pState->inBuffer.empty()) {
    (void)_ctx.dispatch.processHttp1Input(cnxIt);
    // As in completeOutOfBatchRead(): their handlers may have blocked.
    _ctx.maintenance.restartKeepAliveIdleWindow(fd);
    cnxIt = connections.iterator(fd);
    pState = connections.pConnectionState(cnxIt);
  }
  // Then read the bytes left in the socket while reading was paused: edge-triggered polling does not report them again.
  if (pState->readPaused && !pState->isAnyCloseRequested()) {
    pState->readPaused = false;
    completeOutOfBatchRead(fd, handleReadableClient(cnxIt, false));
  } else {
    // The input buffer held the request of the handler, read into the input buffer of the event loop.
    _ctx.io.releaseServedInBuffer(*pState);
  }
}

namespace {

struct ConnectionId {
  NativeHandle fd;
  uint32_t generation;
};

// Closes a connection that only waited for its output to be written: without a real timer fd (Windows, macOS), the
// maintenance may not run often enough to do it.
void CloseIfDrained(internal::ServerContext& ctx, ConnectionId id) {
  const auto cnxIt = ctx.connections.findConnection(id.fd, id.generation);
  if (cnxIt != ctx.connections.end() && ctx.connections.connectionState(cnxIt).canCloseConnectionForDrain()) {
    ctx.io.closeConnection(cnxIt);
  }
}

#ifdef AERONET_ENABLE_HTTP2
// The HTTP/2 connections with output queued by coroutines resumed together, written once for all of them.
class Http2OutputBatch {
 public:
  explicit Http2OutputBatch(internal::ServerContext& ctx) noexcept : _ctx(ctx) {}

  // Adds the connection of 'handler', whose coroutine was just resumed. To call when isDue() is false: there is then
  // room for it.
  void add(internal::ConnectionStorage::ConnectionIt cnxIt, ConnectionId id, http2::Http2ProtocolHandler& handler) {
    if (!handler.isOutputBatched()) {
      if (_connections.empty()) {
        _deadline = std::chrono::steady_clock::now() + kMaxDelay;
      }
      _connections.push_back(id);
      handler.setOutputBatched(true);
    }
    if (handler.pendingOutputSize() > internal::ConnectionIo::kMaxBatchedOutputBytes) {
      _ctx.io.flushOutbound(cnxIt);
    }
  }

  // Tells whether the output must be written before another coroutine is resumed.
  [[nodiscard]] bool isDue() const {
    return !_connections.empty() &&
           (_connections.size() == kMaxConnections || std::chrono::steady_clock::now() >= _deadline);
  }

  void write() {
    for (const ConnectionId id : _connections) {
      const auto cnxIt = _ctx.connections.findConnection(id.fd, id.generation);
      if (cnxIt == _ctx.connections.end() || !_ctx.connections.connectionState(cnxIt).protocolHandler) {
        continue;  // closed by the exception of another coroutine, lingering in the second case
      }
      _ctx.io.serveOrClose(id.fd, [this, cnxIt, id] {
        auto& handler =
            static_cast<http2::Http2ProtocolHandler&>(*_ctx.connections.connectionState(cnxIt).protocolHandler);
        handler.setOutputBatched(false);
        if (handler.hasPendingOutput()) {
          _ctx.io.flushOutbound(cnxIt);
        }
        // The deferred work is not idle time, like a slow synchronous handler (HTTP/1 goes through
        // tryFlushPendingAsyncResponse instead).
        _ctx.maintenance.restartKeepAliveIdleWindow(id.fd);
        CloseIfDrained(_ctx, id);
      });
    }
    _connections.clear();
  }

 private:
  static constexpr uint32_t kMaxConnections = 64;

  // Longest time a response waits for the next coroutines, which may be slow, besides the one running at its end.
  static constexpr std::chrono::milliseconds kMaxDelay{1};

  internal::ServerContext& _ctx;
  std::chrono::steady_clock::time_point _deadline;
  FixedCapacityVector<ConnectionId, kMaxConnections> _connections;
};
#endif

}  // namespace

void SingleHttpServer::processAsyncResumptions() {
  ThreadPoolTaskQueue resumptions = _ctx.updates.take(_ctx.updates.asyncResumptions, _ctx.updates.hasAsyncResumptions);
#ifdef AERONET_ENABLE_HTTP2
  Http2OutputBatch http2Output(_ctx);
#endif
  while (!resumptions.empty()) {
#ifdef AERONET_ENABLE_HTTP2
    if (http2Output.isDue()) {
      http2Output.write();
    }
#endif
    // Copied: the coroutine frame holding it is destroyed below, or reused by the next work of the coroutine.
    const DeferredWork work = static_cast<const DeferredWork&>(resumptions.pop());
    const ConnectionId id{.fd = work.resumePoster.connectionFd, .generation = work.resumePoster.connectionGeneration};
    const auto cnxIt = _ctx.connections.findConnection(id.fd, id.generation);
    if (cnxIt == _ctx.connections.end()) {
      // The connection was closed while the work was running: its coroutine was kept for it, release it now.
      _ctx.connections.releaseOrphanedAsyncTask(id.generation, work.handle, _ctx.config.maxCachedConnections);
      continue;
    }
    _ctx.io.serveOrClose(id.fd, [&] {
#ifdef AERONET_ENABLE_HTTP2
      if (const ConnectionState& state = _ctx.connections.connectionState(cnxIt);
          state.protocol == ProtocolType::Http2 && state.protocolHandler != nullptr) {
        auto& handler = static_cast<http2::Http2ProtocolHandler&>(*state.protocolHandler);
        if (handler.resumeAsyncTaskByHandle(work.handle)) {
          http2Output.add(cnxIt, id, handler);
        }
        return;
      }
#endif
      if (resumeHttp1AsyncHandler(cnxIt, work)) {
#ifdef AERONET_ENABLE_HTTP2
        if (const ConnectionState& state = _ctx.connections.connectionState(cnxIt);
            state.readPaused || !state.inBuffer.empty()) {
          http2Output.write();  // serving the next requests of this connection may take long
        }
#endif
        resumeInputAfterAsyncHandler(id.fd);
      }
      CloseIfDrained(_ctx, id);
    });
  }
#ifdef AERONET_ENABLE_HTTP2
  http2Output.write();
#endif
}

bool SingleHttpServer::resumeHttp1AsyncHandler(ConnectionIt cnxIt, const DeferredWork& work) {
  // The coroutine frame is kept until its deferred work completes: a coroutine created meanwhile cannot have the same
  // address, the handle identifies it.
  AsyncHandlerState* pAsyncState = _ctx.connections.connectionState(cnxIt).pAsyncHandlerState();
  if (pAsyncState == nullptr || !pAsyncState->task.runs(work.handle)) {
    return false;
  }
  pAsyncState->task.onWorkCompleted();
  if (!pAsyncState->active) {
    // Abandoned (its connection is closing) while the work was running.
    pAsyncState->clear();
    return false;
  }
  _ctx.http1.resumeAsyncHandler(cnxIt);
  return !pAsyncState->active;
}

void SingleHttpServer::waitForOrphanedAsyncWork() {
  if (!_ctx.lifecycle.isIdle()) {
    // Still run by another thread, which owns the connections.
    return;
  }
  // Deferred work still running uses the coroutine frame and the request kept for it, and completes by posting to this
  // server: wait for it.
  static constexpr auto kLogPeriod = std::chrono::seconds{5};
  auto nextLog = std::chrono::steady_clock::now() + kLogPeriod;
  while (_ctx.connections.hasOrphanedConnectionStates()) {
    if (_ctx.updates.hasAsyncResumptions.load(std::memory_order_acquire)) {
      processAsyncResumptions();
      continue;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextLog) {
      log::warn("Waiting for the deferred work still running for {} closed connection(s)",
                _ctx.connections.nbOrphanedConnectionStates());
      nextLog = now + kLogPeriod;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
}

}  // namespace aeronet
