#pragma once

#include <functional>
#include <memory>
#include <utility>

#include "aeronet/internal/bytell_hash_map.hpp"

namespace aeronet {

template <typename K, typename V, typename H = std::hash<K>, typename E = std::equal_to<K>,
          typename A = std::allocator<std::pair<K, V>>>
using flat_hash_map = ska::bytell_hash_map<K, V, H, E, A>;

template <typename T, typename H = std::hash<T>, typename E = std::equal_to<T>, typename A = std::allocator<T>>
using flat_hash_set = ska::bytell_hash_set<T, H, E, A>;

}  // namespace aeronet