#pragma once

#include <cstddef>

namespace aeronet::internal {

// Makes room for 'nbElems' elements in 'vec', growing it geometrically: adding them then does not allocate.
template <class Vector>
void ReserveExponential(Vector& vec, std::size_t nbElems) {
  if (vec.capacity() < nbElems) {
    vec.reserve(static_cast<Vector::size_type>(nbElems * 2U));
  }
}

}  // namespace aeronet::internal
