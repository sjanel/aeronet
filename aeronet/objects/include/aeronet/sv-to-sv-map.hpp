#pragma once

#include <string_view>

#include "aeronet/city-hash.hpp"
#include "aeronet/hash-map.hpp"

namespace aeronet {

using SvToSvMap = HashMap<std::string_view, std::string_view, CityHash>;

}