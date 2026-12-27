#include "aeronet/rate-limit.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/duration-string.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/nchars.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

void RateLimitConfig::validate() const {
  if (requestsPerSecond == 0) {
    throw std::invalid_argument("RateLimitConfig.requestsPerSecond must be > 0");
  }
  if (burst < requestsPerSecond) {
    throw std::invalid_argument("RateLimitConfig.burst must be >= requestsPerSecond");
  }
  if (maxKeys == 0) {
    throw std::invalid_argument("RateLimitConfig.maxKeys must be > 0");
  }
  if (idleTtl <= std::chrono::seconds::zero()) {
    throw std::invalid_argument("RateLimitConfig.idleTtl must be > 0");
  }
  if (nbShards == 0) {
    throw std::invalid_argument("RateLimitConfig.nbShards cannot be 0");
  }
}

InMemoryTokenBucketRateLimitStore::InMemoryTokenBucketRateLimitStore(uint8_t nbShards)
    : _shards(std::make_unique<Shard[]>(nbShards)), _nbShards(nbShards) {}

uint32_t InMemoryTokenBucketRateLimitStore::Shard::evict(std::chrono::steady_clock::time_point now,
                                                         std::chrono::milliseconds idleTtl) {
  static constexpr uint32_t kWindowSize = 8;

  const uint32_t initialSize = buckets.size();
  BucketMap::iterator oldest = buckets.end();
  for (uint32_t nbBuckets = std::min(kWindowSize, initialSize); nbBuckets != 0; --nbBuckets) {
    if (evictionHand == buckets.end()) {
      evictionHand = buckets.begin();
    }
    if (now >= DeadlineAfter(evictionHand->second.lastSeen, idleTtl)) {
      evictionHand = buckets.erase(evictionHand);
    } else {
      if (oldest == buckets.end() || evictionHand->second.lastSeen < oldest->second.lastSeen) {
        oldest = evictionHand;
      }
      ++evictionHand;
    }
  }
  if (initialSize != 0 && buckets.size() == initialSize) {
    const BucketMap::iterator next = buckets.erase(oldest);
    if (evictionHand == oldest) {
      evictionHand = next;
    }
  }
  return initialSize - buckets.size();
}

InMemoryTokenBucketRateLimitStore::BucketMap::iterator InMemoryTokenBucketRateLimitStore::addBucket(
    Shard& shard, std::string_view key, std::chrono::steady_clock::time_point now, const RateLimitConfig& config) {
  // Evicting before the insertion spares the new key. The second eviction brings a store above the limit back to it.
  for (int evictionPos = 0; evictionPos < 2 && _size.load(std::memory_order_relaxed) >= config.maxKeys; ++evictionPos) {
    _size.fetch_sub(shard.evict(now, ClampToMilliseconds(config.idleTtl)), std::memory_order_relaxed);
  }

  if (shard.buckets.size() == shard.nbReserved) {
    const std::size_t expectedShardKeys = (static_cast<std::size_t>(config.maxKeys) + _nbShards - 1U) / _nbShards;
    const uint32_t nbReserved = std::max({static_cast<uint32_t>(expectedShardKeys), 2U * shard.nbReserved, 1U});
    shard.evictionHand = {};
    shard.buckets.reserve(nbReserved);
    shard.nbReserved = nbReserved;
  }

  const auto it = shard.buckets.try_emplace(key, static_cast<double>(config.burst), now).first;
  _size.fetch_add(1U, std::memory_order_relaxed);
  return it;
}

RateLimitDecision InMemoryTokenBucketRateLimitStore::consume(std::string_view key,
                                                             std::chrono::steady_clock::time_point now,
                                                             const RateLimitConfig& config) {
  if (key.empty()) {
    return RateLimitDecision::Allow();
  }
  Shard& shard = _shards[CityHash{}(key) % _nbShards];
  std::scoped_lock lock(shard.lock);

  auto it = shard.buckets.find(key);
  if (it == shard.buckets.end()) {
    it = addBucket(shard, key, now, config);
  } else {
    Bucket& bucket = it->second;
    bucket.lastSeen = now;

    const auto elapsed = now - bucket.lastRefill;
    if (elapsed > std::chrono::steady_clock::duration::zero()) {
      const double seconds = std::chrono::duration<double>(elapsed).count();
      bucket.tokens = std::min(static_cast<double>(config.burst), bucket.tokens + (seconds * config.requestsPerSecond));
      bucket.lastRefill = now;
    }
  }

  double& tokens = it->second.tokens;
  if (tokens >= 1.0) [[likely]] {
    tokens -= 1.0;
    return RateLimitDecision::Allow();
  }
  const double missing = 1.0 - tokens;
  const double waitSecondsRaw = missing / static_cast<double>(config.requestsPerSecond);
  const auto waitSeconds = static_cast<uint32_t>(
      std::clamp(std::ceil(waitSecondsRaw), 1.0, static_cast<double>(std::numeric_limits<uint32_t>::max())));
  return RateLimitDecision::Reject(waitSeconds);
}

namespace {

constexpr std::string_view kRedisSlidingWindowScript = R"LUA(
local key = KEYS[1]
local now_ms = tonumber(ARGV[1])
local window_ms = tonumber(ARGV[2])
local limit = tonumber(ARGV[3])

local from_ms = now_ms - window_ms
redis.call('ZREMRANGEBYSCORE', key, '-inf', from_ms)

local count = redis.call('ZCARD', key)
if count >= limit then
  local oldest = redis.call('ZRANGE', key, 0, 0, 'WITHSCORES')
  local retry = 1
  if oldest[2] ~= nil then
    local wait_ms = window_ms - (now_ms - tonumber(oldest[2]))
    if wait_ms > 0 then
      retry = math.ceil(wait_ms / 1000)
    end
  end
  return {0, retry}
end

local member = tostring(now_ms) .. '-' .. tostring(math.random(1000000, 9999999))
redis.call('ZADD', key, now_ms, member)
redis.call('PEXPIRE', key, window_ms)
return {1, 0}
)LUA";

// Placeholder for adapter wiring. Integrators may pre-load script and set this SHA in their callback layer.
constexpr std::string_view kRedisSlidingWindowScriptSha1;

}  // namespace

std::string_view RedisSlidingWindowRateLimitStore::luaSlidingWindowScript() noexcept {
  return kRedisSlidingWindowScript;
}

std::string_view RedisSlidingWindowRateLimitStore::luaSlidingWindowScriptSha1() noexcept {
  return kRedisSlidingWindowScriptSha1;
}

RedisEvalRequest RedisSlidingWindowRateLimitStore::buildConsumeRequest(std::string_view key,
                                                                       std::chrono::steady_clock::time_point now,
                                                                       const RateLimitConfig& config,
                                                                       RawChars& storage) const {
  const uint64_t args[]{
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count()),
      static_cast<uint64_t>(_redisConfig.windowSeconds) * 1000U,
      static_cast<uint64_t>(config.requestsPerSecond) * _redisConfig.windowSeconds,
  };

  RedisEvalRequest req{
      .script = kRedisSlidingWindowScript,
      .scriptSha = kRedisSlidingWindowScriptSha1,
      .key = {},
      .args = {},
      .preferEvalSha = _redisConfig.preferEvalSha,
  };

  storage.clear();
  storage.ensureAvailableCapacity(_redisConfig.namespacePrefix.size() + 1U + key.size() +
                                  (_redisConfig.useHashTag ? 2U : 0U) +
                                  (std::size(args) * nchars(std::numeric_limits<uint64_t>::max())));

  char* const pKey = storage.data();
  char* pEnd = Append(_redisConfig.namespacePrefix, pKey);
  *pEnd++ = ':';
  if (_redisConfig.useHashTag) {
    *pEnd++ = '{';
  }
  pEnd = Append(key, pEnd);
  if (_redisConfig.useHashTag) {
    *pEnd++ = '}';
  }
  req.key = {pKey, pEnd};

  for (std::size_t argPos = 0; argPos < std::size(args); ++argPos) {
    char* const pArg = pEnd;
    pEnd = WriteInt(pArg, args[argPos], ndigits(args[argPos]));
    req.args[argPos] = {pArg, pEnd};
  }
  storage.setEnd(pEnd);

  return req;
}

RateLimitDecision RedisSlidingWindowRateLimitStore::parseConsumeResponse(const RedisEvalResponse& response,
                                                                         const RateLimitConfig& config) {
  if (response.allowed < 0) {
    return config.failOpen ? RateLimitDecision::Allow() : RateLimitDecision::Reject(1);
  }

  if (response.allowed == 1) {
    return RateLimitDecision::Allow();
  }

  if (response.allowed != 0) {
    return RateLimitDecision::Invalid();
  }

  const auto retryAfter =
      static_cast<uint32_t>(std::clamp<int64_t>(response.retryAfterSeconds, 1, std::numeric_limits<uint32_t>::max()));
  return RateLimitDecision::Reject(retryAfter);
}

RateLimitDecision RedisSlidingWindowRateLimitStore::consume(std::string_view key,
                                                            std::chrono::steady_clock::time_point now,
                                                            const RateLimitConfig& config) {
  if (key.empty()) {
    return RateLimitDecision::Allow();
  }

  if (!_callback) {
    return config.failOpen ? RateLimitDecision::Allow() : RateLimitDecision::Reject(1);
  }

  RawChars storage;
  const RedisEvalRequest request = buildConsumeRequest(key, now, config, storage);
  const auto decision = parseConsumeResponse(_callback(request), config);
  if (decision.invalid()) {
    return config.failOpen ? RateLimitDecision::Allow() : RateLimitDecision::Reject(1);
  }
  return decision;
}

}  // namespace aeronet
