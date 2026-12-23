#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string_view>
#include <type_traits>

#include "aeronet/amc-type-traits.hpp"

#ifdef AERONET_ENABLE_GLAZE
#include <string>
#endif

#include "aeronet/decimal-writer.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/internal/raw-bytes-base.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/string-equal-ignore-case.hpp"

namespace aeronet {

// Cold paths of DynamicConcatenatedStrings: log the sizes (and the offset of the separator) of the offending strings,
// then throw std::invalid_argument. They are defined out of line to keep them out of every instantiation. The content
// of the strings is never logged: it may be a secret (such as an Authorization header value) or hold a separator
// (such as CRLF), which would forge log lines.
[[noreturn]] void ThrowDynamicConcatenatedStringsPartContainsSeparator(std::string_view part, std::string_view sep);
[[noreturn]] void ThrowDynamicConcatenatedStringsNameOrValueContainsSeparator(std::string_view name,
                                                                              std::string_view value);

template <const char* Sep, class SizeType = uint64_t>
class DynamicConcatenatedStrings {
 private:
  static_assert(std::is_unsigned_v<SizeType>);

  static constexpr char kNullChar = '\0';

 public:
  static constexpr std::string_view kSep = Sep[0] == '\0' ? std::string_view(&kNullChar, 1UL) : std::string_view(Sep);

  static_assert(!kSep.empty());

  using size_type = SizeType;
#ifdef AERONET_ENABLE_GLAZE
  using value_type = std::string;
#else
  using value_type = std::string_view;
#endif
  using BufferType = RawBytesBase<char, std::string_view, SizeType>;

  DynamicConcatenatedStrings() noexcept = default;

  DynamicConcatenatedStrings(std::initializer_list<std::string_view> initList) {
    std::size_t totalSize = 0UL;
    for (std::string_view str : initList) {
      totalSize += str.size() + kSep.size();
    }
    _buf.reserve(totalSize);
    for (std::string_view str : initList) {
      append(str);
    }
  }

  explicit DynamicConcatenatedStrings(size_type initialCapacity) : _buf(initialCapacity) {}

  // Append a new string part.
  // The string must not contain the separator character.
  void append(std::string_view str) {
    if (str.contains(kSep)) {
      ThrowDynamicConcatenatedStringsPartContainsSeparator(str, kSep);
    }
    _buf.ensureAvailableCapacityExponential(str.size() + kSep.size());
    char* pData = _buf.data() + _buf.size();
    pData = Append(str, pData);
    pData = AppendFixed<kSep>(pData);
    _buf.setEnd(pData);
  }

  // Append a new string part, from the string representation of an integral value.
  void append(std::unsigned_integral auto value) {
    const auto nbDigitsValue = ndigits(value);
    _buf.ensureAvailableCapacityExponential(static_cast<std::size_t>(std::is_signed_v<decltype(value)>) + kSep.size() +
                                            nbDigitsValue);

    char* pData = _buf.data() + _buf.size();
    pData = WriteInt(pData, value, nbDigitsValue);
    pData = AppendFixed<kSep>(pData);
    _buf.setEnd(pData);
  }

  void appendAsHttp1Header(std::string_view name, std::string_view value) {
    static_assert(kSep == http::CRLF,
                  "DynamicConcatenatedStrings::appendAsHttp1Header: separator must be CRLF for HTTP/1.1 headers");
    if (name.contains(kSep) || value.contains(kSep)) {
      ThrowDynamicConcatenatedStringsNameOrValueContainsSeparator(name, value);
    }
    _buf.ensureAvailableCapacityExponential(name.size() + http::HeaderSep.size() + value.size() + kSep.size());

    char* pData = _buf.data() + _buf.size();
    pData = Append(name, pData);
    pData = AppendFixed<http::HeaderSep>(pData);
    pData = Append(value, pData);
    pData = AppendFixed<kSep>(pData);

    _buf.setEnd(pData);
  }

  // Replace all the parts with those of a range, whose elements convert to std::string_view.
  // The range must not refer to the content of this object.
  template <class R>
  void assign(R&& parts) {
    clear();
    for (auto&& part : parts) {
      append(std::string_view(part));
    }
  }

  // Insert one element for native Glaze readable array support.
  void emplace(value_type str) { append(str); }

  // Check whether a given part is already contained.
  [[nodiscard]] bool contains(std::string_view part) const noexcept {
    for (std::string_view remaining = _buf; !remaining.empty();) {
      const auto nextSep = remaining.find(kSep);
      if (nextSep == part.size() && std::memcmp(remaining.data(), part.data(), nextSep) == 0) {
        return true;
      }
      remaining.remove_prefix(nextSep + kSep.size());
    }
    return false;
  }

  // Check whether a given part is already contained (case-insensitive).
  [[nodiscard]] bool containsCI(std::string_view part) const noexcept {
    for (std::string_view remaining = _buf; !remaining.empty();) {
      const auto nextSep = remaining.find(kSep);
      // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
      if (CaseInsensitiveEqual(std::string_view{remaining.data(), nextSep}, part)) {
        return true;
      }
      remaining.remove_prefix(nextSep + kSep.size());
    }
    return false;
  }

  // Non-allocating forward iterator over the concatenated parts. Yields std::string_view for each part.
  class iterator {
   public:
#ifdef AERONET_ENABLE_GLAZE
    using value_type = std::string;
#else
    using value_type = std::string_view;
#endif
    using reference = std::string_view;
    using pointer = const std::string_view*;
    using difference_type = std::ptrdiff_t;
    using iterator_category = std::forward_iterator_tag;

    iterator() noexcept = default;

    auto operator*() const noexcept { return _cur; }
    auto operator->() const noexcept { return &_cur; }

    iterator& operator++() noexcept {
      advance();
      return *this;
    }

    iterator operator++(int) noexcept {
      iterator tmp = *this;
      advance();
      return tmp;
    }

    bool operator==(const iterator&) const noexcept = default;

   private:
    friend class DynamicConcatenatedStrings<Sep, SizeType>;

    iterator(const char* first, const char* last) noexcept : _cur(first, last), _end(last) { advance(true); }

    void advance(bool init = false) noexcept {
      if ((init && _cur.empty()) || _cur.data() + _cur.size() + kSep.size() == _end) {
        _cur = {};
        _end = nullptr;
      } else {
        const char* begPtr = init ? _cur.data() : _cur.data() + _cur.size() + kSep.size();
        const auto sepPos = std::string_view(begPtr, _end).find(kSep);
        assert(sepPos != std::string_view::npos);
        _cur = std::string_view(begPtr, begPtr + sepPos);
      }
    }

    std::string_view _cur;
    const char* _end = nullptr;
  };

  // Range helpers
  [[nodiscard]] iterator begin() const noexcept { return {_buf.data(), _buf.data() + _buf.size()}; }

  [[nodiscard]] iterator end() const noexcept { return {}; }

  // Get the full concatenated string, without the last separator.
  // So if there are N elements, it will be size of all elements plus (N-1) * sep.size()
  [[nodiscard]] std::string_view fullString() const noexcept { return {_buf.data(), fullSize()}; }

  // Get the full concatenated string with the last separator.
  // Includes the last separator (so N elements + N separators)
  [[nodiscard]] std::string_view fullStringWithLastSep() const noexcept { return {_buf.data(), fullSizeWithLastSep()}; }

  // Get the full size of the concatenated string without the last separator
  // So if there are N elements, it will be size of all elements plus (N-1) * sep.size()
  [[nodiscard]] size_type fullSize() const noexcept {
    return _buf.size() == 0 ? 0 : (_buf.size() - static_cast<size_type>(kSep.size()));
  }

  // Get the full size of the concatenated string
  // Includes the last separator (so N elements + N separators)
  [[nodiscard]] size_type fullSizeWithLastSep() const noexcept { return _buf.size(); }

  // Check if there are no concatenated strings
  [[nodiscard]] bool empty() const noexcept { return _buf.empty(); }

  // Clear all concatenated strings
  void clear() noexcept { _buf.clear(); }

  // Number of concatenated parts.
  [[nodiscard]] size_type size() const noexcept { return nbConcatenatedStrings(); }

  // Get the number of concatenated strings
  [[nodiscard]] size_type nbConcatenatedStrings() const noexcept {
    size_type count = 0;
    std::string_view sv = _buf;
    for (std::string_view::size_type pos = 0; pos < sv.size(); ++count) {
      pos = sv.find(kSep, pos) + kSep.size();
    }
    return count;
  }

  // Get the current capacity of the internal buffer
  [[nodiscard]] size_type internalBufferCapacity() const noexcept { return _buf.capacity(); }

  bool operator==(const DynamicConcatenatedStrings& other) const noexcept = default;

  using trivially_relocatable = amc::is_trivially_relocatable<BufferType>::type;

 private:
  BufferType _buf;
};

}  // namespace aeronet
