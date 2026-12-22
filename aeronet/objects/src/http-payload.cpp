#include "aeronet/http-payload.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/file-payload.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"

namespace aeronet {

namespace {

// Content of a representation that cannot grow: std::string_view, RawCharsSuffix, CharBuffer or BytesBuffer.
template <class T>
std::string_view AsImmutableView(const T& val) noexcept {
  if constexpr (std::is_same_v<T, std::string_view>) {
    return val;
  } else if constexpr (requires { val.view(); }) {
    return val.view();
  } else {
    return {reinterpret_cast<const char*>(val.first.get()), val.second};
  }
}

// Copies 'content' into a RawChars with room for 'capa' more bytes.
RawChars CopyWithRoom(std::string_view content, std::size_t capa) {
  RawChars rawChars(content.size() + capa);
  rawChars.unchecked_append(content);
  return rawChars;
}

}  // namespace

void HttpPayload::RawCharsSuffix::Free::operator()(char* ptr) const noexcept { std::free(ptr); }

HttpPayload::RawCharsSuffix::RawCharsSuffix(RawChars rawChars, std::size_t suffixOffset) noexcept
    : offset(suffixOffset) {
  assert(offset <= rawChars.size());
  size = rawChars.size() - offset;
  buffer.reset(rawChars.release());
}

HttpPayload::HttpPayload(const HttpPayload& rhs) {
  std::visit(
      [this](const auto& val) {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, RawCharsSuffix> || std::is_same_v<T, CharBuffer> ||
                      std::is_same_v<T, BytesBuffer>) {
          _data = RawChars(AsImmutableView(val));
        } else {
          _data = val;
        }
      },
      rhs._data);
}

HttpPayload& HttpPayload::operator=(const HttpPayload& rhs) {
  if (this != &rhs) {
    HttpPayload tmp(rhs);
    _data = std::move(tmp._data);
  }
  return *this;
}

// Notes on the NOLINT below: clang-tidy raises "bugprone-exception-escape" here because
// std::visit can potentially throw if one of the visitor operations throws. However,
// in practise it's not possible because no constructor nor move operations of HttpPayload can leave variant in a
// throwing state. Therefore we suppress the warning to keep the noexcept.

// NOLINTNEXTLINE(bugprone-exception-escape)
std::size_t HttpPayload::size() const noexcept {
  return std::visit(
      [](const auto& val) -> std::size_t {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> ||
                      std::is_same_v<T, std::vector<char>> || std::is_same_v<T, std::vector<std::byte>> ||
                      std::is_same_v<T, RawChars>) {
          return val.size();
        } else if constexpr (std::is_same_v<T, RawCharsSuffix>) {
          return val.size;
        } else if constexpr (std::is_same_v<T, CharBuffer> || std::is_same_v<T, BytesBuffer>) {
          return val.second;
        } else {
          return 0;
        }
      },
      _data);
}

// NOLINTNEXTLINE(bugprone-exception-escape)
char* HttpPayload::data() noexcept {
  return std::visit(
      [](auto& val) -> char* {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<char>> ||
                      std::is_same_v<T, RawChars>) {
          return val.data();
        } else if constexpr (std::is_same_v<T, RawCharsSuffix>) {
          return val.size == 0 ? nullptr : val.buffer.get() + val.offset;
        } else if constexpr (std::is_same_v<T, std::vector<std::byte>>) {
          return reinterpret_cast<char*>(val.data());
        } else if constexpr (std::is_same_v<T, CharBuffer>) {
          return val.first.get();
        } else if constexpr (std::is_same_v<T, BytesBuffer>) {
          return reinterpret_cast<char*>(val.first.get());
        } else {
          return nullptr;
        }
      },
      _data);
}

// NOLINTNEXTLINE(bugprone-exception-escape)
std::string_view HttpPayload::view() const noexcept {
  return std::visit(
      [](auto const& val) -> std::string_view {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string_view>) {
          if (IsSvSizeOnlyView(val)) {
            return {};
          }
          return val;
        } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, RawChars>) {
          return val;
        } else if constexpr (std::is_same_v<T, std::vector<char>> || std::is_same_v<T, std::vector<std::byte>>) {
          return {reinterpret_cast<const char*>(val.data()), val.size()};
        } else if constexpr (std::is_same_v<T, std::monostate> || std::is_same_v<T, FilePayload>) {
          return {};
        } else {
          return AsImmutableView(val);
        }
      },
      _data);
}

void HttpPayload::append(const char* data, std::size_t size) {
  assert(!isFilePayload());
  std::visit(
      [this, data, size](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          _data = RawChars(data, size);
        } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, RawChars>) {
          val.append(data, size);
        } else if constexpr (std::is_same_v<T, std::vector<char>> || std::is_same_v<T, std::vector<std::byte>>) {
          const auto* buf = reinterpret_cast<const typename T::value_type*>(data);
          val.insert(val.end(), buf, buf + size);
        } else if constexpr (!std::is_same_v<T, FilePayload>) {
          RawChars rawChars = CopyWithRoom(AsImmutableView(val), size);
          rawChars.unchecked_append(data, size);
          _data = std::move(rawChars);
        }
      },
      _data);
}

namespace {

template <class Vec>
std::size_t AppendToVector(Vec& vec, std::size_t maxLen, HttpPayload::WriterRef writer) {
  const std::size_t oldSize = vec.size();
  // A vector cannot expose uninitialized elements: zero-fill the writer area (within the reserved capacity).
  vec.resize(oldSize + maxLen);
  std::size_t written;
  try {
    written = writer(reinterpret_cast<char*>(vec.data()) + oldSize);
  } catch (...) {
    vec.resize(oldSize);
    throw;
  }
  assert(written <= maxLen);
  vec.resize(oldSize + written);  // shrinking never reallocates
  return written;
}

}  // namespace

std::size_t HttpPayload::append(std::size_t maxLen, WriterRef writer) {
  assert(!isFilePayload());
  // Exponential growth - switches the representations that cannot grow (and an empty payload) to RawChars.
  ensureAvailableCapacityExponential(maxLen);

  if (auto* pStr = std::get_if<std::string>(&_data)) {
    const std::size_t oldSize = pStr->size();
    std::size_t written = 0;
    std::exception_ptr writerException;
    // Unlike resize(), does not zero-fill the writer area. The operation must not throw (precondition of
    // resize_and_overwrite, libstdc++ would empty the string): a writer exception is rethrown after it.
    pStr->resize_and_overwrite(oldSize + maxLen, [&](char* data, std::size_t) noexcept {
      try {
        written = writer(data + oldSize);
      } catch (...) {
        writerException = std::current_exception();
      }
      return oldSize + written;
    });
    if (writerException) {
      std::rethrow_exception(writerException);
    }
    assert(written <= maxLen);
    return written;
  }
  if (auto* pVec = std::get_if<std::vector<char>>(&_data)) {
    return AppendToVector(*pVec, maxLen, writer);
  }
  if (auto* pVec = std::get_if<std::vector<std::byte>>(&_data)) {
    return AppendToVector(*pVec, maxLen, writer);
  }

  auto* pRawChars = std::get_if<RawChars>(&_data);
  assert(pRawChars != nullptr);
  const std::size_t written = writer(pRawChars->end());
  assert(written <= maxLen);
  pRawChars->addSize(written);
  return written;
}

namespace {

template <bool Exponential, class Variant>
void EnsureAvailableCapacity(Variant& data, std::size_t capa) {
  std::visit(
      [&data, capa](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          data = RawChars(capa);
        } else if constexpr (std::is_same_v<T, RawChars>) {
          if constexpr (Exponential) {
            val.ensureAvailableCapacityExponential(capa);
          } else {
            val.ensureAvailableCapacity(capa);
          }
        } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<char>> ||
                             std::is_same_v<T, std::vector<std::byte>>) {
          if constexpr (Exponential) {
#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
            T newVal;
            newVal.reserve(val.size() + capa);
            newVal.insert(newVal.end(), val.begin(), val.end());
            val.swap(newVal);
#else
            if (val.capacity() - val.size() < capa) {
              val.reserve(std::max(val.size() + capa, val.capacity() * 2U));
            }
#endif
          } else {
            val.reserve(val.size() + capa);
          }
        } else if constexpr (!std::is_same_v<T, FilePayload>) {
          data = CopyWithRoom(AsImmutableView(val), capa);
        }
      },
      data);
}

}  // namespace

void HttpPayload::ensureAvailableCapacity(std::size_t capa) {
  assert(!isFilePayload());
  EnsureAvailableCapacity<false>(_data, capa);
}

void HttpPayload::ensureAvailableCapacityExponential(std::size_t capa) {
  assert(!isFilePayload());
  EnsureAvailableCapacity<true>(_data, capa);
}

// Inserts bytes at position 'pos'.
// May switch representation to RawChars for unsupported storage types.
void HttpPayload::insert(std::size_t pos, std::string_view data) {
  if (data.empty()) {
    return;
  }
  assert(pos <= size());
  assert(!isFilePayload());
  std::visit(
      [this, pos, data](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
          _data = RawChars(data);
        } else if constexpr (std::is_same_v<T, std::string>) {
          val.insert(pos, data.data(), data.size());
        } else if constexpr (std::is_same_v<T, std::vector<char>> || std::is_same_v<T, std::vector<std::byte>>) {
          const auto* buf = reinterpret_cast<const typename T::value_type*>(data.data());
          val.insert(val.begin() + static_cast<std::ptrdiff_t>(pos), buf, buf + data.size());
        } else if constexpr (std::is_same_v<T, RawChars>) {
          val.ensureAvailableCapacityExponential(data.size());
          const auto oldSize = val.size();
          val.addSize(data.size());
          char* base = val.data();
          std::memmove(base + pos + data.size(), base + pos, oldSize - pos);
          Copy(data, base + pos);
        } else if constexpr (!std::is_same_v<T, FilePayload>) {
          const std::string_view content = AsImmutableView(val);
          RawChars rawChars = CopyWithRoom(content.substr(0, pos), content.size() - pos + data.size());
          rawChars.unchecked_append(data);
          rawChars.unchecked_append(content.substr(pos));
          _data = std::move(rawChars);
        }
      },
      _data);
}

void HttpPayload::addSize(std::size_t sz) {
  assert(!isFilePayload());
  std::visit(
      [sz](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<char>> ||
                      std::is_same_v<T, std::vector<std::byte>>) {
          assert(val.size() + sz <= val.capacity());  // it should not reallocate at this point
          val.resize(val.size() + sz);
        } else if constexpr (std::is_same_v<T, RawChars>) {
          val.addSize(sz);
        } else {
          throw std::logic_error("Cannot call addSize on this HttpPayload representation");
        }
      },
      _data);
}

void HttpPayload::truncate(std::size_t newSize) {
  assert(!isFilePayload() && newSize <= size());
  std::visit(
      [newSize](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<char>> ||
                      std::is_same_v<T, std::vector<std::byte>>) {
          val.resize(newSize);
        } else if constexpr (std::is_same_v<T, RawChars>) {
          val.setSize(newSize);
        } else {
          throw std::logic_error("Cannot call truncate on this HttpPayload representation");
        }
      },
      _data);
}

void HttpPayload::shrink_to_fit() {
  std::visit(
      [this](auto& val) -> void {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::vector<char>> ||
                      std::is_same_v<T, std::vector<std::byte>> || std::is_same_v<T, RawChars>) {
          val.shrink_to_fit();
        } else if constexpr (std::is_same_v<T, RawCharsSuffix>) {
          RawChars body(val.view());
          body.shrink_to_fit();
          _data = std::move(body);
        }
        // do not do anything if CharBuffer or BytesBuffer, it does not provide such functionality
      },
      _data);
}

}  // namespace aeronet
