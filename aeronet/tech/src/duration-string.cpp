#include "aeronet/duration-string.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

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

using UnitDuration = std::pair<std::string_view, AbsDuration>;

constexpr UnitDuration kDurationUnits[]{
    {"y", std::chrono::years(1)},   {"mon", std::chrono::months(1)}, {"w", std::chrono::weeks(1)},
    {"d", std::chrono::days(1)},    {"d", std::chrono::days(1)},     {"h", std::chrono::hours(1)},
    {"m", std::chrono::minutes(1)}, {"s", std::chrono::seconds(1)},  {"ms", std::chrono::milliseconds(1)},
};

constexpr char kInvalidTimeDurationUnitMsg[] =
    "Cannot parse time duration '{}'. Accepted time units are 'y, mon, w, d, h, m (minutes), s and ms'";

constexpr AbsDuration Abs(std::chrono::milliseconds dur) {
  const auto count = static_cast<uint64_t>(dur.count());
  return AbsDuration{dur.count() < 0 ? 0U - count : count};
}

constexpr auto AdvanceSpaces(const char* ptr, const char* end) {
  while (ptr < end && isspace(*ptr)) {
    ++ptr;
  }
  return ptr;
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

    beg = AdvanceSpaces(beg, end);
    const auto unitFirst = beg;
    while (beg < end && islower(*beg)) {
      ++beg;
    }
    const auto it = std::ranges::find_if(kDurationUnits, [unitFirst, beg](const auto& durationUnitWithDuration) {
      return durationUnitWithDuration.first.size() == static_cast<std::string_view::size_type>(beg - unitFirst) &&
             std::memcmp(unitFirst, durationUnitWithDuration.first.data(), static_cast<std::size_t>(beg - unitFirst)) ==
                 0;
    });
    if (it == std::end(kDurationUnits)) {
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
    log::critical(kInvalidTimeDurationUnitMsg, durationStr);
    throw std::invalid_argument("Cannot parse time duration");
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
      log::critical(kInvalidTimeDurationUnitMsg, durationStr);
      throw std::invalid_argument("Cannot parse time duration");
    }

    beg = AdvanceSpaces(beg, end);
    const auto unitFirst = beg;
    while (beg < end && islower(*beg)) {
      ++beg;
    }
    const auto it = std::ranges::find_if(kDurationUnits, [unitFirst, beg](const auto& durationUnitWithDuration) {
      return durationUnitWithDuration.first.size() == static_cast<std::string_view::size_type>(beg - unitFirst) &&
             std::memcmp(unitFirst, durationUnitWithDuration.first.data(), static_cast<std::size_t>(beg - unitFirst)) ==
                 0;
    });
    if (it == std::end(kDurationUnits) || timeAmount > (max - ret) / it->second) {
      log::critical(kInvalidTimeDurationUnitMsg, durationStr);
      throw std::invalid_argument("Cannot parse time duration");
    }
    ret += timeAmount * it->second;
    beg = AdvanceSpaces(beg, end);
  }

  return std::chrono::milliseconds{static_cast<int64_t>(isNegative ? 0U - ret.count() : ret.count())};
}

namespace {

bool AdjustWithUnit(UnitDuration unitDuration, AbsDuration& dur, int& nbSignificantUnits, RawChars32& ret) {
  if (dur >= unitDuration.second) {
    const uint64_t countInThisDurationUnit = dur / unitDuration.second;
    const auto nDigitsCountInThisDurationUnit = ndigits(countInThisDurationUnit);

    ret.ensureAvailableCapacityExponential(nDigitsCountInThisDurationUnit + unitDuration.first.size());

    auto ptr = WriteInt(ret.data() + ret.size(), countInThisDurationUnit, nDigitsCountInThisDurationUnit);
    ptr = Append(unitDuration.first, ptr);
    ret.setEnd(ptr);

    dur -= countInThisDurationUnit * unitDuration.second;
    if (--nbSignificantUnits == 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

RawChars32 DurationToString(std::chrono::milliseconds dur, int nbSignificantUnits) {
  RawChars32 ret;

  if (dur == std::chrono::milliseconds{0}) {
    ret.append("0ms");
  } else {
    if (dur < std::chrono::milliseconds{0}) {
      ret.push_back('-');
    }

    AbsDuration absDur = Abs(dur);
    (void)std::ranges::find_if(kDurationUnits, [&absDur, &nbSignificantUnits, &ret](const auto& unitDuration) {
      return AdjustWithUnit(unitDuration, absDur, nbSignificantUnits, ret);
    });
  }

  return ret;
}

std::string_view::size_type DurationLen(std::chrono::milliseconds dur, int nbSignificantUnits) {
  std::string_view::size_type ret = 0;
  if (dur < std::chrono::milliseconds{0}) {
    ret += 1;
  }

  AbsDuration absDur = Abs(dur);
  (void)std::ranges::find_if(kDurationUnits, [&absDur, &nbSignificantUnits, &ret](const auto& unitDuration) {
    if (absDur >= unitDuration.second) {
      const uint64_t countInThisDurationUnit = absDur / unitDuration.second;
      ret += ndigits(countInThisDurationUnit);
      ret += unitDuration.first.size();
      absDur -= countInThisDurationUnit * unitDuration.second;
      if (--nbSignificantUnits == 0) {
        return true;
      }
    }
    return false;
  });

  return ret;
}

}  // namespace aeronet
