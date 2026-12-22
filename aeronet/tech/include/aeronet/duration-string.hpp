#pragma once

#include <algorithm>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

/// 'dur' saturated to the range of std::chrono::milliseconds, to which it then converts without overflow.
template <class Rep, class Period>
constexpr auto ClampToMilliseconds(std::chrono::duration<Rep, Period> dur) {
  using Dur = std::chrono::duration<std::chrono::milliseconds::rep, Period>;
  return std::clamp<Dur>(dur, std::chrono::duration_cast<Dur>(std::chrono::milliseconds::min()),
                         std::chrono::duration_cast<Dur>(std::chrono::milliseconds::max()));
}

/// Check if 'str' starts with a Duration.
/// Returns the duration string length (0 if no duration detected)
std::string_view::size_type DurationLen(std::string_view str);

/// Parse given string representation of a duration and return the duration.
/// Amounts and units may be separated by spaces. For example:
/// "1h45min" is allowed, as well as "1h 45min" and "1 h 45      min "
/// Throws std::invalid_argument if the string is malformed, or if the duration overflows std::chrono::milliseconds.
std::chrono::milliseconds ParseDuration(std::string_view durationStr);

/// Create a string representation of given duration.
/// No spaces are inserted between a couple of units. For example:
/// "1y6mon" instead of "1y 6mon" will be returned
/// The 'nbSignificantUnits' parameter allows to specify the number of units to display.
RawChars32 DurationToString(std::chrono::milliseconds dur, int nbSignificantUnits = 10);

/// Same for the coarser units, saturated to the range of std::chrono::milliseconds that ParseDuration() reads back.
template <class Rep, class Period>
RawChars32 DurationToString(std::chrono::duration<Rep, Period> dur, int nbSignificantUnits = 10) {
  return DurationToString(std::chrono::milliseconds{ClampToMilliseconds(dur)}, nbSignificantUnits);
}

/// Computes the length of the string representation of given duration, with given number of significant units.
std::string_view::size_type DurationLen(std::chrono::milliseconds dur, int nbSignificantUnits = 10);

template <class Rep, class Period>
std::string_view::size_type DurationLen(std::chrono::duration<Rep, Period> dur, int nbSignificantUnits = 10) {
  return DurationLen(std::chrono::milliseconds{ClampToMilliseconds(dur)}, nbSignificantUnits);
}

}  // namespace aeronet
