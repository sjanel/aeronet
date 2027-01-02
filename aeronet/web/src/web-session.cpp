#include "aeronet/internal/web-session.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/city-hash.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/web-client-config.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

// The pages have a document.cookie: the cookie jar of the HTTP client is enabled.
WebClientConfig WithCookies(WebClientConfig config) {
  if (!config.http.cookies.enabled()) {
    config.http.withCookies();
  }
  return config;
}

// Mixed into the hash of the code of a module: the same code at the same URL compiles to another bytecode as a
// classic script (a UMD bundle can be both).
constexpr uint64_t kModuleHashSalt = 0x9E3779B97F4A7C15ULL;

}  // namespace

StorageArea::Item::Item(std::string_view key, std::string_view value)
    : _chars(key.size() + value.size()), _keySize(static_cast<uint32_t>(key.size())) {
  _chars.unchecked_append(key);
  _chars.unchecked_append(value);
}

void StorageArea::Item::setValue(std::string_view value) {
  _chars.reserve(_keySize + value.size());
  _chars.setSize(_keySize);
  _chars.unchecked_append(value);
}

vector<StorageArea::Item>::size_type StorageArea::lowerBound(std::string_view key) const noexcept {
  return static_cast<vector<Item>::size_type>(std::ranges::lower_bound(_items, key, {}, &Item::key) - _items.begin());
}

const StorageArea::Item* StorageArea::find(std::string_view key) const noexcept {
  const auto pos = lowerBound(key);
  return pos != _items.size() && _items[pos].key() == key ? &_items[pos] : nullptr;
}

bool StorageArea::set(std::string_view key, std::string_view value) {
  const auto pos = lowerBound(key);
  const bool exists = pos != _items.size() && _items[pos].key() == key;
  const std::size_t oldBytes = exists ? key.size() + _items[pos].value().size() : 0;
  const std::size_t bytes = _bytes - oldBytes + key.size() + value.size();
  if (bytes > kMaxBytes) {
    return false;
  }
  if (exists) {
    _items[pos].setValue(value);
  } else {
    _items.emplace(_items.begin() + pos, key, value);
  }
  _bytes = static_cast<uint32_t>(bytes);
  return true;
}

void StorageArea::remove(std::string_view key) {
  const auto pos = lowerBound(key);
  if (pos != _items.size() && _items[pos].key() == key) {
    _bytes -= static_cast<uint32_t>(key.size() + _items[pos].value().size());
    _items.erase(_items.begin() + pos);
  }
}

void StorageArea::clear() noexcept {
  _items.clear();
  _bytes = 0;
}

ScriptCache::Script::Script(std::string_view url, std::string_view code, bool module) noexcept
    : url(url), code(code), hash(CityHash{}(code) ^ (module ? kModuleHashSalt : 0U)) {}

ScriptCache::Entry* ScriptCache::entryOf(const Script& script) noexcept {
  const auto entryIt = std::ranges::find_if(_entries, [&script](const Entry& entry) {
    return entry.size == script.code.size() && entry.hash == script.hash && std::string_view(entry.url) == script.url;
  });
  return entryIt == _entries.end() ? nullptr : &*entryIt;
}

std::span<const std::byte> ScriptCache::find(const Script& script) noexcept {
  Entry* pEntry = entryOf(script);
  if (pEntry == nullptr) {
    return {};
  }
  pEntry->lastUse = ++_sequence;
  return {pEntry->bytecode.data(), pEntry->bytecode.size()};
}

void ScriptCache::store(const Script& script, std::span<const std::byte> bytecode) {
  if (bytecode.size() > _maxBytes) {
    return;
  }

  Entry* pEntry = entryOf(script);
  if (pEntry == nullptr) {
    pEntry = &_entries.emplace_back(RawChars32(script.url), RawBytes(), script.hash, 0, script.code.size());
  }

  // Counted once copied: a failed copy leaves the entry as it was.
  const std::size_t previousSize = pEntry->bytecode.size();
  pEntry->bytecode.assign(bytecode.data(), bytecode.size());
  _bytes = _bytes - previousSize + bytecode.size();
  pEntry->lastUse = ++_sequence;

  if (_readings == 0) {
    trim();
  }
}

void ScriptCache::trim() noexcept {
  // The most recently used entry fits alone: it stays.
  while (_bytes > _maxBytes) {
    const auto oldestIt = std::ranges::min_element(_entries, {}, &Entry::lastUse);
    _bytes -= oldestIt->bytecode.size();
    _entries.erase(oldestIt);
  }
}

StorageArea& StorageAreas::area(std::string_view origin) {
  const auto areaIt = std::ranges::find(_areas, origin, &StorageArea::origin);
  return areaIt == _areas.end() ? _areas.emplace_back(origin) : *areaIt;
}

WebSession::WebSession(WebClientConfig cfg)
    : config(WithCookies(std::move(cfg))),
      http(config.http),
      compiled{{}, {}, ScriptCache(config.maxScriptCacheBytes)} {}

bool WebSession::allows(std::string_view url) const noexcept {
  return config.allowedOrigins.empty() ||
         std::ranges::any_of(config.allowedOrigins, [origin = OriginOf(url)](std::string_view allowed) {
           return MatchesOrigin(origin, allowed);
         });
}

}  // namespace aeronet::internal
