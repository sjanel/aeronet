#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>

#include "aeronet/raw-chars.hpp"

namespace aeronet {

// A simple std::string_view buffer, lighter to compile than a vector<std::string_view> (no amc/vector.hpp).
// Backed by a RawChars32: sizes and capacities are counted in string views, the storage is malloc'ed (aligned for it).
// Not by a RawBytes32: its std::span<const std::byte> view type is ~20 ms of instantiation in each TU using it.
class StringViewBuffer {
 public:
  static_assert(std::is_trivially_copyable_v<std::string_view>);
  static_assert(alignof(std::string_view) <= alignof(std::max_align_t));

  [[nodiscard]] bool empty() const noexcept { return _buffer.empty(); }

  /// Removes all the views, keeps the capacity.
  void clear() noexcept { _buffer.clear(); }

  /// Ensures room for 'nbStringViews' views after the current ones, growing the capacity exponentially if needed.
  /// Throws std::bad_alloc if the allocation fails, std::overflow_error if the capacity exceeds 4 GiB.
  void ensureAvailableCapacityExponential(uint32_t nbStringViews) {
    _buffer.ensureAvailableCapacityExponential(nbStringViews * sizeof(std::string_view));
  }

  [[nodiscard]] std::string_view* data() noexcept { return reinterpret_cast<std::string_view*>(_buffer.data()); }

  [[nodiscard]] const std::string_view* data() const noexcept {
    return reinterpret_cast<const std::string_view*>(_buffer.data());
  }

  [[nodiscard]] uint32_t size() const noexcept {
    return static_cast<uint32_t>(_buffer.size() / sizeof(std::string_view));
  }

  [[nodiscard]] uint32_t capacity() const noexcept {
    return static_cast<uint32_t>(_buffer.capacity() / sizeof(std::string_view));
  }

  [[nodiscard]] std::string_view* begin() noexcept { return data(); }
  [[nodiscard]] const std::string_view* begin() const noexcept { return data(); }

  // The end is computed from the size in bytes, not from 'data() + size()': that would divide the size by
  // sizeof(std::string_view) to multiply it back, which the compiler cannot elide.
  [[nodiscard]] std::string_view* end() noexcept { return reinterpret_cast<std::string_view*>(_buffer.end()); }

  [[nodiscard]] const std::string_view* end() const noexcept {
    return reinterpret_cast<const std::string_view*>(_buffer.end());
  }

  /// Appends the view of 'sz' chars starting at 'pStr', growing the capacity exponentially if needed.
  void emplace_back(const char* pStr, std::size_t sz) {
    _buffer.ensureAvailableCapacityExponential(sizeof(std::string_view));
    std::construct_at(end(), pStr, sz);
    _buffer.addSize(sizeof(std::string_view));
  }

  void push_back(std::string_view elem) { emplace_back(elem.data(), elem.size()); }

  /// Sets the end of the buffer to 'pSv', after views were written by the caller in [end(), pSv) within the capacity
  /// (see ensureAvailableCapacityExponential()). 'pSv' may be before the current end to drop views.
  void setEnd(std::string_view* pSv) noexcept { _buffer.setEnd(reinterpret_cast<char*>(pSv)); }

  /// Releases memory of a mostly unused buffer: halves the capacity when under 25% used and above 1 KiB, else no-op.
  void shrink_to_fit() noexcept { _buffer.shrink_to_fit(); }

 private:
  RawChars32 _buffer;
};

}  // namespace aeronet