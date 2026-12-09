#include "test-server-context.hpp"

#include <ctime>
#include <utility>

#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/date-header-cache.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/router.hpp"

namespace aeronet::test {
namespace {

// The wall clock of the tests: kCachedDate, in seconds since the epoch.
std::time_t CachedDateSeconds(std::time_t* /*unused*/) { return 784111777; }

}  // namespace

TestServerContext::TestServerContext(HttpServerConfig config, Router router)
    : ServerContext(std::move(config), std::move(router)) {
  dateHeader = ::aeronet::internal::DateHeaderCache(&CachedDateSeconds);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // As the first run of a server.
  ensureThreadPool();
#endif
  // As the start of a server: per-route limits clamped to the global ones.
  this->router.clampConfigs(this->config.maxHeaderBytes, this->config.maxBodyBytes);
}

}  // namespace aeronet::test
