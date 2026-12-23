#include "aeronet/duration-string.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "aeronet/cctype.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

namespace {
// Absolute value of a duration, unsigned to also hold the one of std::chrono::milliseconds::min().
using AbsDuration = std::chrono::duration<uint64_t, std::chrono::milliseconds::period>;

struct DurationUnit {
  std::string_view name;
  AbsDuration duration;
};

// From the largest to the smallest
constexpr DurationUnit kDurationUnits[]{
    {"y", std::chrono::years(1)},   {"mon", std::chrono::months(1)},      {"w", std::chrono::weeks(1)},
    {"d", std::chrono::days(1)},    {"h", std::chrono::hours(1)},         {"m", std::chrono::minutes(1)},
    {"s", std::chrono::seconds(1)}, {"ms", std::chrono::milliseconds(1)},
};

constexpr AbsDuration Abs(std::chrono::milliseconds dur) {
  const auto count = static_cast<uint64_t>(dur.count());
  return AbsDuration{dur.count() < 0 ? 0U - count : count};
}

constexpr const char* AdvanceSpaces(const char* ptr, const char* end) {
  while (ptr < end && isspace(*ptr)) {
    ++ptr;
  }
  return ptr;
}

// Reads a unit at 'ptr', after optional spaces, and moves 'ptr' to its end. Returns nullptr if it is not a known one.
constexpr const DurationUnit* ParseUnit(const char*& ptr, const char* end) {
  ptr = AdvanceSpaces(ptr, end);
  const char* unitFirst = ptr;
  while (ptr < end && islower(*ptr)) {
    ++ptr;
  }
  const auto* it = std::ranges::find(kDurationUnits, std::string_view(unitFirst, ptr), &DurationUnit::name);
  return it == std::end(kDurationUnits) ? nullptr : it;
}

[[noreturn]] void ThrowInvalidDuration(std::string_view durationStr) {
  log::critical("Cannot parse time duration '{}'. Accepted time units are 'y, mon, w, d, h, m (minutes), s and ms'",
                durationStr);
  throw std::invalid_argument("Cannot parse time duration");
}

// Splits 'dur' into units, from the largest one: calls fn(amount, unit name) for each unit with a non zero amount, at
// most 'nbSignificantUnits' times.
template <class Fn>
void ForEachUnit(AbsDuration dur, int nbSignificantUnits, Fn fn) {
  for (const auto& [name, unitDuration] : kDurationUnits) {
    if (dur >= unitDuration) {
      const uint64_t amount = dur / unitDuration;
      fn(amount, name);
      dur -= amount * unitDuration;
      if (--nbSignificantUnits == 0) {
        break;
      }
    }
  }
}

}  // namespace

std::string_view::size_type DurationLen(std::string_view str) {
  std::string_view::size_type ret{};

  bool negativeSignAllowed = true;

  const char* beg = str.data();
  const char* end = str.data() + str.size();
  while (beg < end) {
    beg = AdvanceSpaces(beg, end);

    int64_t value;
    const auto [ptr, err] = std::from_chars(beg, end, value);
    if (err != std::errc()) {
      break;
    }

    if (value < 0) {
      if (negativeSignAllowed) {
        negativeSignAllowed = false;
      } else {
        break;  // Several negative values are not allowed
      }
    }

    beg = ptr;
    if (ParseUnit(beg, end) == nullptr) {
      break;
    }

    // There is a substring with size 'charPos' that represents a duration
    ret = static_cast<std::string_view::size_type>(beg - str.data());
  }

  return ret;
}

std::chrono::milliseconds ParseDuration(std::string_view durationStr) {
  const char* beg = durationStr.data();
  const char* end = durationStr.data() + durationStr.size();

  beg = AdvanceSpaces(beg, end);

  const bool isNegative = beg < end && *beg == '-';
  if (isNegative) {
    beg = AdvanceSpaces(++beg, end);
  }

  if (beg == end) {
    ThrowInvalidDuration(durationStr);
  }

  const AbsDuration max = Abs(isNegative ? std::chrono::milliseconds::min() : std::chrono::milliseconds::max());
  AbsDuration ret{};
  while (beg < end) {
    const auto intFirst = beg;

    while (beg < end && isdigit(*beg)) {
      ++beg;
    }

    // Fails without any digit, or if the amount does not fit in 64 bits
    uint64_t timeAmount{};
    if (std::from_chars(intFirst, beg, timeAmount).ec != std::errc()) {
      ThrowInvalidDuration(durationStr);
    }

    const DurationUnit* pUnit = ParseUnit(beg, end);
    if (pUnit == nullptr || timeAmount > (max - ret) / pUnit->duration) {
      ThrowInvalidDuration(durationStr);
    }
    ret += timeAmount * pUnit->duration;
    beg = AdvanceSpaces(beg, end);
  }

  return std::chrono::milliseconds{static_cast<int64_t>(isNegative ? 0U - ret.count() : ret.count())};
}

RawChars32 DurationToString(std::chrono::milliseconds dur, int nbSignificantUnits) {
  RawChars32 ret;

  if (dur == std::chrono::milliseconds{0}) {
    ret.append("0ms");
  } else {
    if (dur < std::chrono::milliseconds{0}) {
      ret.push_back('-');
    }
    ForEachUnit(Abs(dur), nbSignificantUnits, [&ret](uint64_t amount, std::string_view unitName) {
      const auto nbDigits = ndigits(amount);
      ret.ensureAvailableCapacityExponential(nbDigits + unitName.size());
      ret.setEnd(Append(unitName, WriteUInt(ret.data() + ret.size(), amount, nbDigits)));
    });
  }

  return ret;
}

std::string_view::size_type DurationLen(std::chrono::milliseconds dur, int nbSignificantUnits) {
  std::string_view::size_type ret = dur < std::chrono::milliseconds{0} ? 1U : 0U;
  ForEachUnit(Abs(dur), nbSignificantUnits,
              [&ret](uint64_t amount, std::string_view unitName) { ret += ndigits(amount) + unitName.size(); });
  return ret;
}

}  // namespace aeronet
