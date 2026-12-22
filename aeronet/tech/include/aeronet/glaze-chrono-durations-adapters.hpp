#pragma once

#include <cassert>
#include <concepts>
#include <cstdint>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <glaze/yaml.hpp>  // IWYU pragma: keep
#include <stdexcept>
#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/duration-string.hpp"

// ============================================================================
// Glaze custom adapters for the durations of the configuration objects
// ============================================================================

namespace aeronet {

template <class T>
concept ChronoDuration = std::same_as<T, std::chrono::milliseconds> || std::same_as<T, std::chrono::seconds>;

}  // namespace aeronet

// Disables the generic (de)serialization of durations of Glaze, as a number.
template <aeronet::ChronoDuration D>
struct glz::meta<D> {
  static constexpr bool custom_read = true;
  static constexpr bool custom_write = true;
};

namespace glz {

// Read from a duration string ("5s", "1m30s"), or in JSON from an integer too, in the unit of the duration.
// Error if it does not fit in milliseconds.
template <uint32_t Format, aeronet::ChronoDuration D>
  requires(Format == JSON || Format == YAML)
struct from<Format, D> {
  template <auto Opts>
  static void op(D& value, is_context auto&& ctx, auto&& it, auto&& end) {
    if constexpr (Format == JSON) {
      // Glaze already consumed JSON whitespace before calling custom reader
      assert(it >= end || (*it != ' ' && *it != '\t' && *it != '\n' && *it != '\r'));
      if (it >= end || *it != '"') {
        typename D::rep count{};
        from<Format, typename D::rep>::template op<Opts>(count, ctx, it, end);
        if (bool(ctx.error)) {
          return;
        }
        if (const D dur{count}; aeronet::ClampToMilliseconds(dur) == dur) {
          value = dur;
        } else {
          ctx.error = error_code::parse_error;
        }
        return;
      }
    }
    std::string str;
    from<Format, std::string>::template op<Opts>(str, ctx, it, end);
    if (bool(ctx.error)) {
      return;
    }
    try {
      value = std::chrono::duration_cast<D>(aeronet::ParseDuration(str));
    } catch ([[maybe_unused]] const std::invalid_argument& ex) {
      ctx.error = error_code::parse_error;
    }
  }
};

// Written as a duration string, saturated to the range of milliseconds.
template <uint32_t Format, aeronet::ChronoDuration D>
  requires(Format == JSON || Format == YAML)
struct to<Format, D> {
  template <auto Opts, is_context Ctx, class B, class IX>
  static void op(const D& value, Ctx&& ctx, B&& buffer, IX&& ix) {
    const auto str = aeronet::DurationToString(value);
    serialize<Format>::template op<Opts>(std::string_view(str), ctx, buffer, ix);
  }
};

}  // namespace glz
