#pragma once

#include "aeronet/amc-type-traits.hpp"  // IWYU pragma: keep

#define AMC_NONSTD_FEATURES
#include <amc/hashset.hpp>
#undef AMC_NONSTD_FEATURES

namespace aeronet {

// Elements in an array, in insertion order until one is erased, indexed by a SIMD table: the default choice.
using amc::HashSet;

// Elements in the slots of the index: for small trivially relocatable elements, inserted and erased continually.
using amc::FlatHashSet;

}  // namespace aeronet
