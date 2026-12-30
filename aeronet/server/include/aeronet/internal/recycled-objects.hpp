#pragma once

#include <cstddef>
#include <memory>
#include <utility>

#include "aeronet/vector.hpp"

namespace aeronet::internal {

/// Objects that the connections of an event loop use for a short time each, kept with the memory they allocated: the
/// last one recycled, still in the CPU caches, is used first.
template <class T>
class RecycledObjects {
 public:
  /// Returns a recycled object, or a new one if there is none. At most 'maxObjects' are expected to be recycled.
  [[nodiscard]] std::unique_ptr<T> acquire(std::size_t maxObjects) {
    if (_objects.empty()) {
      // Once: recycle() then never allocates.
      _objects.reserve(static_cast<vector<std::unique_ptr<T>>::size_type>(maxObjects));
      return std::make_unique<T>();
    }
    return _objects.pop_back_val();
  }

  /// Keeps 'pObject', made as good as new by the caller, unless 'maxObjects' are already kept.
  void recycle(std::unique_ptr<T> pObject, std::size_t maxObjects) noexcept {
    // maxObjects may have changed since the last acquire() (a configuration update).
    if (_objects.size() < maxObjects && _objects.size() < _objects.capacity()) {
      _objects.push_back(std::move(pObject));
    }
  }

 private:
  vector<std::unique_ptr<T>> _objects;
};

}  // namespace aeronet::internal
