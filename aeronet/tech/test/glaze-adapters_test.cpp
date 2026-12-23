#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/concatenated-strings.hpp"
#include "aeronet/glaze-chrono-durations-adapters.hpp"
#include "aeronet/static-concatenated-strings.hpp"

namespace aeronet {

namespace {

static_assert(glz::meta<std::chrono::milliseconds>::custom_read);
static_assert(glz::meta<std::chrono::seconds>::custom_write);
static_assert(glz::readable_array_t<ConcatenatedStrings>);
static_assert(glz::writable_array_t<ConcatenatedStrings>);
static_assert(glz::readable_array_t<ConcatenatedStrings32>);
static_assert(glz::writable_array_t<ConcatenatedStrings32>);

using StaticParts3 = StaticConcatenatedStrings<3, uint32_t>;

static_assert(glz::readable_array_t<StaticParts3>);
static_assert(glz::writable_array_t<StaticParts3>);

template <typename StringRange>
std::vector<std::string> CollectStrings(const StringRange& values) {
  std::vector<std::string> result;
  for (auto value : values) {
    result.emplace_back(value);
  }
  return result;
}

template <class D>
class GlazeDurationTest : public ::testing::Test {};

}  // namespace

TEST(GlazeAdaptersTest, JsonSecondsRejectInvalidDurationString) {
  std::chrono::seconds value{};

  auto error = glz::read_json(value, R"("invalid")");

  EXPECT_TRUE(bool(error));
}

TEST(GlazeAdaptersTest, YamlMillisecondsRejectInvalidDurationString) {
  std::chrono::milliseconds value{};

  auto error = glz::read<glz::opts{.format = glz::YAML}>(value, "invalid");

  EXPECT_TRUE(bool(error));
}

TEST(GlazeAdaptersTest, YamlSecondsRejectInvalidDurationString) {
  std::chrono::seconds value{};

  auto error = glz::read<glz::opts{.format = glz::YAML}>(value, "invalid");

  EXPECT_TRUE(bool(error));
}

using ChronoDurations = ::testing::Types<std::chrono::milliseconds, std::chrono::seconds>;
TYPED_TEST_SUITE(GlazeDurationTest, ChronoDurations);

TYPED_TEST(GlazeDurationTest, RoundTripsAsDurationString) {
  static constexpr TypeParam kValue = std::chrono::minutes{1} + std::chrono::seconds{30};

  const auto json = glz::write_json(kValue);
  ASSERT_TRUE(json);
  EXPECT_EQ(json.value(), R"("1m30s")");
  TypeParam fromJson{};
  EXPECT_FALSE(bool(glz::read_json(fromJson, json.value())));
  EXPECT_EQ(fromJson, kValue);

  const auto yaml = glz::write<glz::opts{.format = glz::YAML}>(kValue);
  ASSERT_TRUE(yaml);
  TypeParam fromYaml{};
  EXPECT_FALSE(bool(glz::read<glz::opts{.format = glz::YAML}>(fromYaml, yaml.value())));
  EXPECT_EQ(fromYaml, kValue);
}

TYPED_TEST(GlazeDurationTest, JsonIntegerIsACountInTheUnitOfTheDuration) {
  TypeParam value{};
  EXPECT_FALSE(bool(glz::read_json(value, "42")));
  EXPECT_EQ(value, TypeParam{42});

  // neither an integer nor a string: the value is left untouched
  for (std::string_view json : {"1.5", "null", "99999999999999999999", ""}) {
    EXPECT_TRUE(bool(glz::read_json(value, json))) << json;
    EXPECT_EQ(value, TypeParam{42}) << json;
  }
}

TYPED_TEST(GlazeDurationTest, OverflowingStringIsAParseError) {
  TypeParam value{42};

  // an amount beyond 64 bits, and one beyond 64 bits once in milliseconds
  for (std::string_view str : {R"("99999999999999999999s")", R"("300000000y")"}) {
    EXPECT_EQ(glz::read_json(value, str).ec, glz::error_code::parse_error) << str;
    EXPECT_EQ(glz::read<glz::opts{.format = glz::YAML}>(value, str).ec, glz::error_code::parse_error) << str;
    EXPECT_EQ(value, TypeParam{42}) << str;
  }
}

TYPED_TEST(GlazeDurationTest, ExtremeDurationsSaturateToMilliseconds) {
  static constexpr auto kMin = std::chrono::duration_cast<TypeParam>(std::chrono::milliseconds::min());
  static constexpr auto kMax = std::chrono::duration_cast<TypeParam>(std::chrono::milliseconds::max());

  for (const auto& [value, expected] : {std::array{TypeParam::max(), kMax}, std::array{TypeParam::min(), kMin}}) {
    const auto json = glz::write_json(value);
    ASSERT_TRUE(json);
    TypeParam fromJson{};
    EXPECT_FALSE(bool(glz::read_json(fromJson, json.value()))) << json.value();
    EXPECT_EQ(fromJson, expected) << json.value();

    const auto yaml = glz::write<glz::opts{.format = glz::YAML}>(value);
    ASSERT_TRUE(yaml);
    TypeParam fromYaml{};
    EXPECT_FALSE(bool(glz::read<glz::opts{.format = glz::YAML}>(fromYaml, yaml.value()))) << yaml.value();
    EXPECT_EQ(fromYaml, expected) << yaml.value();

    TypeParam fromInteger{};
    EXPECT_FALSE(bool(glz::read_json(fromInteger, std::to_string(expected.count())))) << expected.count();
    EXPECT_EQ(fromInteger, expected);
  }
}

TEST(GlazeAdaptersTest, JsonIntegerSecondsOverflowingMillisecondsIsAParseError) {
  std::chrono::seconds value{42};

  for (std::string_view json :
       {"9223372036854776", "-9223372036854776", "9223372036854775807", "-9223372036854775808"}) {
    EXPECT_EQ(glz::read_json(value, json).ec, glz::error_code::parse_error) << json;
    EXPECT_EQ(value, std::chrono::seconds{42}) << json;
  }
}

TYPED_TEST(GlazeDurationTest, MalformedStringReportsTheSyntaxError) {
  TypeParam value{42};

  // unterminated string, invalid escape sequence
  for (std::string_view json : {R"("5s)", R"("\q")"}) {
    const auto error = glz::read_json(value, json);
    EXPECT_TRUE(bool(error)) << json;
    EXPECT_NE(error.ec, glz::error_code::parse_error) << json;
  }
  const auto error = glz::read<glz::opts{.format = glz::YAML}>(value, R"("5s)");
  EXPECT_TRUE(bool(error));
  EXPECT_NE(error.ec, glz::error_code::parse_error);

  EXPECT_EQ(value, TypeParam{42});
}

TEST(GlazeAdaptersTest, ConcatenatedStrings32JsonRoundTripNonEmpty) {
  ConcatenatedStrings32 original{"alpha", "beta"};

  auto json = glz::write_json(original);
  ASSERT_TRUE(json);

  ConcatenatedStrings32 loaded;
  auto error = glz::read_json(loaded, json.value());
  ASSERT_FALSE(bool(error));

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"alpha", "beta"}));
}

TEST(GlazeAdaptersTest, ConcatenatedStrings32YamlRoundTripNonEmpty) {
  ConcatenatedStrings32 original{"alpha", "beta"};

  auto yaml = glz::write<glz::opts{.format = glz::YAML}>(original);
  ASSERT_TRUE(yaml);

  ConcatenatedStrings32 loaded;
  auto error = glz::read<glz::opts{.format = glz::YAML}>(loaded, yaml.value());
  ASSERT_FALSE(bool(error)) << glz::format_error(error, yaml.value());

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"alpha", "beta"}));
}

TEST(GlazeAdaptersTest, ConcatenatedStringsJsonRoundTripNonEmpty) {
  ConcatenatedStrings original{"gamma", "delta"};

  auto json = glz::write_json(original);
  ASSERT_TRUE(json);

  ConcatenatedStrings loaded;
  auto error = glz::read_json(loaded, json.value());
  ASSERT_FALSE(bool(error));

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"gamma", "delta"}));
}

TEST(GlazeAdaptersTest, ConcatenatedStringsYamlRoundTripNonEmpty) {
  ConcatenatedStrings original{"gamma", "delta"};

  auto yaml = glz::write<glz::opts{.format = glz::YAML}>(original);
  ASSERT_TRUE(yaml);

  ConcatenatedStrings loaded;
  auto error = glz::read<glz::opts{.format = glz::YAML}>(loaded, yaml.value());
  ASSERT_FALSE(bool(error)) << glz::format_error(error, yaml.value());

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"gamma", "delta"}));
}

TEST(GlazeAdaptersTest, ConcatenatedStringsAppendRejectsPartWithSeparator) {
  ConcatenatedStrings loaded;

  std::string invalid{"ab"};
  invalid.push_back('\0');
  invalid += "cd";

  EXPECT_THROW(loaded.append(invalid), std::invalid_argument);
}

TEST(GlazeAdaptersTest, StaticConcatenatedStringsJsonRoundTrip) {
  StaticParts3 original{"alpha", "beta", "gamma"};

  auto json = glz::write_json(original);
  ASSERT_TRUE(json);

  EXPECT_EQ(json.value(), R"(["alpha","beta","gamma"])");

  StaticParts3 loaded;
  auto error = glz::read_json(loaded, json.value());
  ASSERT_FALSE(bool(error));

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"alpha", "beta", "gamma"}));
}

TEST(GlazeAdaptersTest, StaticConcatenatedStringsYamlRoundTrip) {
  StaticParts3 original{"a", "b", "c"};

  auto yaml = glz::write<glz::opts{.format = glz::YAML}>(original);
  ASSERT_TRUE(yaml);

  StaticParts3 loaded;
  auto error = glz::read<glz::opts{.format = glz::YAML}>(loaded, yaml.value());
  ASSERT_FALSE(bool(error));

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(GlazeAdaptersTest, StaticConcatenatedStringsJsonRejectsTooManyParts) {
  StaticParts3 loaded;

  EXPECT_THROW(static_cast<void>(glz::read_json(loaded, R"(["a", "b", "c", "d"])")), std::length_error);
}

TEST(GlazeAdaptersTest, StaticConcatenatedStringsJsonShortInputFillsMissingWithEmpty) {
  StaticParts3 loaded;

  auto error = glz::read_json(loaded, R"(["x", "y"])");
  ASSERT_FALSE(bool(error));

  EXPECT_EQ(CollectStrings(loaded), (std::vector<std::string>{"x", "y", ""}));
}

}  // namespace aeronet