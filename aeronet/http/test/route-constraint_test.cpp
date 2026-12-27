#include "aeronet/route-constraint.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <regex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/object-array-pool.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {
namespace {

vector<uint32_t> usedPerAtom;
const auto Matches = [](const RouteConstraint& rc, std::string_view value) { return rc.matches(value, usedPerAtom); };

// ============================================================================
// Basic unconstrained behavior
// ============================================================================

TEST(RouteConstraintTest, DefaultConstructedIsUnconstrained) {
  RouteConstraint rc;
  EXPECT_TRUE(rc.empty());
  EXPECT_TRUE(Matches(rc, "anything"));
  EXPECT_TRUE(Matches(rc, ""));
  EXPECT_EQ(rc.pattern(), "");
}

TEST(RouteConstraintTest, EmptyPatternReturnsUnconstrained) {
  RouteConstraint rc;
  EXPECT_TRUE(rc.empty());
  EXPECT_TRUE(Matches(rc, "anything"));
}

TEST(RouteConstraintTest, IsMoveOnly) {
  static_assert(!std::is_copy_constructible_v<RouteConstraint>);
  static_assert(!std::is_copy_assignable_v<RouteConstraint>);
  static_assert(std::is_move_constructible_v<RouteConstraint>);
  static_assert(std::is_move_assignable_v<RouteConstraint>);
}

TEST(RouteConstraintTest, StorageBackedConstructorCopiesPatternIntoPool) {
  ObjectArrayPool<char> charStorage;
  std::string pattern = "[0-9]+";

  RouteConstraint rc(pattern, charStorage);
  pattern[0] = 'x';

  EXPECT_EQ(rc.pattern(), "[0-9]+");
  EXPECT_TRUE(Matches(rc, "123"));
}

// ============================================================================
// Character classes
// ============================================================================

TEST(RouteConstraintTest, DigitClassPlus) {
  auto rc = RouteConstraint("[0-9]+");
  EXPECT_FALSE(rc.empty());
  EXPECT_EQ(rc.pattern(), "[0-9]+");

  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "0"));
  EXPECT_TRUE(Matches(rc, "9999999"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, "12a3"));
  EXPECT_FALSE(Matches(rc, "12 3"));
}

TEST(RouteConstraintTest, AlphaClassPlus) {
  auto rc = RouteConstraint("[a-zA-Z]+");

  EXPECT_TRUE(Matches(rc, "hello"));
  EXPECT_TRUE(Matches(rc, "World"));
  EXPECT_TRUE(Matches(rc, "Z"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "hello123"));
  EXPECT_FALSE(Matches(rc, "hello world"));
}

TEST(RouteConstraintTest, AlphanumericWithSpecialChars) {
  auto rc = RouteConstraint("[a-zA-Z0-9/._-]+");

  EXPECT_TRUE(Matches(rc, "hello/world"));
  EXPECT_TRUE(Matches(rc, "file.txt"));
  EXPECT_TRUE(Matches(rc, "path/to/file_name-v2.0"));
  EXPECT_TRUE(Matches(rc, "a"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "path with spaces"));
  EXPECT_FALSE(Matches(rc, "path@special"));
}

TEST(RouteConstraintTest, NegatedCharClass) {
  auto rc = RouteConstraint("[^/]+");

  EXPECT_TRUE(Matches(rc, "hello"));
  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "a-b_c"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "hello/world"));
  EXPECT_FALSE(Matches(rc, "/"));
}

// ============================================================================
// Quantifiers
// ============================================================================

TEST(RouteConstraintTest, StarQuantifier) {
  auto rc = RouteConstraint("[0-9]*");

  EXPECT_TRUE(Matches(rc, ""));
  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "0"));
}

TEST(RouteConstraintTest, QuestionQuantifier) {
  auto rc = RouteConstraint("[0-9]?");

  EXPECT_TRUE(Matches(rc, ""));
  EXPECT_TRUE(Matches(rc, "5"));
  EXPECT_FALSE(Matches(rc, "55"));
}

TEST(RouteConstraintTest, ExactRepetition) {
  auto rc = RouteConstraint("[0-9]{3}");

  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "000"));
  EXPECT_FALSE(Matches(rc, "12"));
  EXPECT_FALSE(Matches(rc, "1234"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, RangeRepetition) {
  auto rc = RouteConstraint("[0-9]{2,4}");

  EXPECT_FALSE(Matches(rc, "1"));
  EXPECT_TRUE(Matches(rc, "12"));
  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "1234"));
  EXPECT_FALSE(Matches(rc, "12345"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, OpenEndedRepetition) {
  auto rc = RouteConstraint("[a-z]{2,}");

  EXPECT_FALSE(Matches(rc, "a"));
  EXPECT_TRUE(Matches(rc, "ab"));
  EXPECT_TRUE(Matches(rc, "abcdefghijklmnopqrstuvwxyz"));
  EXPECT_FALSE(Matches(rc, ""));
}

// ============================================================================
// Dot (any character)
// ============================================================================

TEST(RouteConstraintTest, DotPlus) {
  auto rc = RouteConstraint(".+");

  EXPECT_TRUE(Matches(rc, "anything"));
  EXPECT_TRUE(Matches(rc, "x"));
  EXPECT_TRUE(Matches(rc, "123!@#"));
  EXPECT_TRUE(Matches(rc, "café"));  // UTF-8 accented character
  EXPECT_FALSE(Matches(rc, "\n"));
  EXPECT_FALSE(Matches(rc, "\r"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, DotExactRepetition) {
  auto rc = RouteConstraint(".{3}");

  EXPECT_TRUE(Matches(rc, "abc"));
  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_FALSE(Matches(rc, "ab"));
  EXPECT_FALSE(Matches(rc, "abcd"));
}

TEST(RouteConstraintTest, ZeroExactRepetitionMatchesOnlyEmpty) {
  auto rc = RouteConstraint("[0-9]{0}");

  EXPECT_TRUE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "0"));
  EXPECT_FALSE(Matches(rc, "123"));
}

// ============================================================================
// Shorthand character classes
// ============================================================================

TEST(RouteConstraintTest, BackslashD) {
  auto rc = RouteConstraint("\\d+");

  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "0"));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, BackslashW) {
  auto rc = RouteConstraint("\\w+");

  EXPECT_TRUE(Matches(rc, "hello_world"));
  EXPECT_TRUE(Matches(rc, "Test123"));
  EXPECT_TRUE(Matches(rc, "_"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "hello world"));
  EXPECT_FALSE(Matches(rc, "hi!"));
}

TEST(RouteConstraintTest, BackslashS) {
  auto rc = RouteConstraint("\\s+");

  EXPECT_TRUE(Matches(rc, " "));
  EXPECT_TRUE(Matches(rc, "\t\n"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "hello"));
}

// ============================================================================
// Mixed patterns (multiple atoms)
// ============================================================================

TEST(RouteConstraintTest, LettersThenDigits) {
  auto rc = RouteConstraint("[a-z]+[0-9]+");

  EXPECT_TRUE(Matches(rc, "abc123"));
  EXPECT_TRUE(Matches(rc, "x1"));
  EXPECT_FALSE(Matches(rc, "123abc"));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, "123"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, LiteralPrefix) {
  auto rc = RouteConstraint("v[0-9]+");

  EXPECT_TRUE(Matches(rc, "v1"));
  EXPECT_TRUE(Matches(rc, "v123"));
  EXPECT_FALSE(Matches(rc, "v"));
  EXPECT_FALSE(Matches(rc, "1"));
  EXPECT_FALSE(Matches(rc, "V1"));
}

TEST(RouteConstraintTest, UuidLikePattern) {
  auto rc = RouteConstraint("[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}");

  EXPECT_TRUE(Matches(rc, "550e8400-e29b-41d4-a716-446655440000"));
  EXPECT_FALSE(Matches(rc, "550e8400-e29b-41d4-a716-44665544000"));    // too short
  EXPECT_FALSE(Matches(rc, "550e8400-e29b-41d4-a716-4466554400000"));  // too long
  EXPECT_FALSE(Matches(rc, "ZZZZZZZZ-e29b-41d4-a716-446655440000"));   // non-hex
}

// ============================================================================
// std::regex fallback (complex patterns)
// ============================================================================

TEST(RouteConstraintTest, AlternationFallsBackToRegex) {
  auto rc = RouteConstraint("(json|xml|yaml)");

  EXPECT_FALSE(rc.empty());
  EXPECT_TRUE(Matches(rc, "json"));
  EXPECT_TRUE(Matches(rc, "xml"));
  EXPECT_TRUE(Matches(rc, "yaml"));
  EXPECT_FALSE(Matches(rc, "csv"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, PipeAlternationFallsBackToRegex) {
  auto rc = RouteConstraint("foo|bar|baz");

  EXPECT_TRUE(Matches(rc, "foo"));
  EXPECT_TRUE(Matches(rc, "bar"));
  EXPECT_TRUE(Matches(rc, "baz"));
  EXPECT_FALSE(Matches(rc, "qux"));
}

TEST(RouteConstraintTest, LiteralBracesNotQuantifierFallback) {
  // Braces that don't match quantifier shape should fall back to std::regex and match successfully.
  auto rc = RouteConstraint("[0-9]+{abc}");
  EXPECT_FALSE(rc.empty());
  EXPECT_TRUE(Matches(rc, "123{abc}"));
  EXPECT_FALSE(Matches(rc, "123"));
}

// ============================================================================
// Error cases
// ============================================================================

TEST(RouteConstraintTest, UnterminatedCharClassThrows) {
  EXPECT_THROW(RouteConstraint("[0-9"), std::regex_error);
  EXPECT_THROW(RouteConstraint("["), std::regex_error);
}

TEST(RouteConstraintTest, InvalidRegexThrows) {
  // This pattern uses alternation (falls to regex) but has unbalanced parens
  EXPECT_THROW(RouteConstraint("(abc"), std::regex_error);
}

TEST(RouteConstraintTest, MalformedQuantifierThrows) { EXPECT_THROW(RouteConstraint("[0-9]{abc}"), std::regex_error); }

// ============================================================================
// Copy and move semantics
// ============================================================================

TEST(RouteConstraintTest, MoveConstruction) {
  auto rc = RouteConstraint("[0-9]+");
  RouteConstraint moved(std::move(rc));

  EXPECT_FALSE(moved.empty());
  EXPECT_TRUE(Matches(moved, "123"));
}

TEST(RouteConstraintTest, MoveAssignment) {
  auto rc = RouteConstraint("[0-9]+");
  RouteConstraint moved;
  moved = std::move(rc);

  EXPECT_FALSE(moved.empty());
  EXPECT_TRUE(Matches(moved, "123"));
}

// ============================================================================
// Edge cases for the fast matcher
// ============================================================================

TEST(RouteConstraintTest, SingleCharLiteral) {
  auto rc = RouteConstraint("x");

  EXPECT_TRUE(Matches(rc, "x"));
  EXPECT_FALSE(Matches(rc, "y"));
  EXPECT_FALSE(Matches(rc, "xx"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, EscapedDot) {
  auto rc = RouteConstraint("\\.");

  EXPECT_TRUE(Matches(rc, "."));
  EXPECT_FALSE(Matches(rc, "a"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, EscapedBackslash) {
  auto rc = RouteConstraint("\\\\");

  EXPECT_TRUE(Matches(rc, "\\"));
  EXPECT_FALSE(Matches(rc, "a"));
}

TEST(RouteConstraintTest, GreedyBacktracking) {
  // Pattern: [a-z]+b matches "aab" because the greedy [a-z]+ must backtrack
  auto rc = RouteConstraint("[a-z]+b");

  EXPECT_TRUE(Matches(rc, "ab"));
  EXPECT_TRUE(Matches(rc, "aab"));
  EXPECT_TRUE(Matches(rc, "xyzb"));
  EXPECT_FALSE(Matches(rc, "xyz"));
  EXPECT_FALSE(Matches(rc, "b"));  // [a-z]+ needs at least 1 char before 'b'
}

// ============================================================================
// Shorthands inside character classes (coverage)
// ============================================================================

TEST(RouteConstraintTest, ShorthandDigitInsideCharClass) {
  auto rc = RouteConstraint("[\\d]+");

  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_TRUE(Matches(rc, "0"));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, ShorthandWordInsideCharClass) {
  auto rc = RouteConstraint("[\\w]+");

  EXPECT_TRUE(Matches(rc, "hello_123"));
  EXPECT_TRUE(Matches(rc, "A"));
  EXPECT_FALSE(Matches(rc, ""));
  EXPECT_FALSE(Matches(rc, "!@#"));
}

TEST(RouteConstraintTest, ShorthandSpaceInsideCharClass) {
  auto rc = RouteConstraint("[\\s]+");

  EXPECT_TRUE(Matches(rc, " \t\n"));
  EXPECT_TRUE(Matches(rc, " "));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, ""));
}

// ============================================================================
// Negated shorthands (coverage for \D, \W, \S)
// ============================================================================

TEST(RouteConstraintTest, BackslashCapitalD) {
  auto rc = RouteConstraint("\\D+");

  EXPECT_TRUE(Matches(rc, "abc"));
  EXPECT_TRUE(Matches(rc, "!@#"));
  EXPECT_FALSE(Matches(rc, "123"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, BackslashCapitalW) {
  auto rc = RouteConstraint("\\W+");

  EXPECT_TRUE(Matches(rc, "!@#"));
  EXPECT_TRUE(Matches(rc, " "));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, "123"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, BackslashCapitalS) {
  auto rc = RouteConstraint("\\S+");

  EXPECT_TRUE(Matches(rc, "abc"));
  EXPECT_TRUE(Matches(rc, "123!@#"));
  EXPECT_FALSE(Matches(rc, " "));
  EXPECT_FALSE(Matches(rc, "\t"));
  EXPECT_FALSE(Matches(rc, ""));
}

// ============================================================================
// Anchors fall back to regex (coverage for ^ and $)
// ============================================================================

TEST(RouteConstraintTest, AnchorCaretFallsBackToRegex) {
  auto rc = RouteConstraint("^[0-9]+$");

  EXPECT_TRUE(Matches(rc, "123"));
  EXPECT_FALSE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, AnchorDollarFallsBackToRegex) {
  auto rc = RouteConstraint("[a-z]+$");

  EXPECT_TRUE(Matches(rc, "hello"));
  EXPECT_FALSE(Matches(rc, "HELLO"));
}

// ============================================================================
// Escaped range end inside character class (coverage for [a-\n])
// ============================================================================

TEST(RouteConstraintTest, EscapedRangeEndInCharClass) {
  // Range from '!' to '\/' (escaped /)
  auto rc = RouteConstraint("[!-\\/]+");

  EXPECT_TRUE(Matches(rc, "!\"#$%&'()*+,-./"));
  EXPECT_TRUE(Matches(rc, "!"));
  EXPECT_FALSE(Matches(rc, "0"));
  EXPECT_FALSE(Matches(rc, ""));
}

TEST(RouteConstraintTest, EscapedLiteralInsideCharClass) {
  // [\\.] — escaped dot inside char class (literal dot only)
  auto rc = RouteConstraint("[\\\\.]+");

  EXPECT_TRUE(Matches(rc, "..."));
  EXPECT_TRUE(Matches(rc, "."));
  EXPECT_FALSE(Matches(rc, "a"));
  EXPECT_FALSE(Matches(rc, ""));
}

// ============================================================================
// Trailing backslash (coverage)
// ============================================================================

TEST(RouteConstraintTest, TrailingBackslashFallsBackToRegex) {
  // A trailing backslash makes tryCompileFast return nullptr.
  // std::regex will also reject it, so it should throw.
  EXPECT_THROW(RouteConstraint("abc\\"), std::regex_error);
}

// ============================================================================
// Closing paren alone falls back to regex (coverage)
// ============================================================================

TEST(RouteConstraintTest, CloseParenFallsBackToRegex) {
  // ')' without matching '(' — std::regex should reject it
  EXPECT_THROW(RouteConstraint(")abc"), std::regex_error);
}

// ============================================================================
// Backslash at end of character class (coverage: escape inside [] at end of pattern)
// ============================================================================

TEST(RouteConstraintTest, BackslashAtEndOfCharClass) {
  // '[\\' — escape at end of char class without anything following, unterminated
  EXPECT_THROW(RouteConstraint("[\\"), std::regex_error);
}

// ============================================================================
// Escaped range end where pattern is too short (coverage: pos+3 >= size)
// ============================================================================

TEST(RouteConstraintTest, EscapedRangeEndTruncated) {
  // '[a-\\' — range with escaped end but no char after backslash, unterminated
  EXPECT_THROW(RouteConstraint("[a-\\"), std::regex_error);
}

// ============================================================================
// Malformed quantifier: {n,m without closing brace (coverage)
// ============================================================================

TEST(RouteConstraintTest, MalformedQuantifierNoClosingBrace) {
  EXPECT_THROW(RouteConstraint("[a-z]{2,3"), std::regex_error);
}

TEST(RouteConstraintTest, MalformedQuantifierBadChar) {
  // {2,3x} — non-digit, non-} after maxVal
  EXPECT_THROW(RouteConstraint("[a-z]{2,3x}"), std::regex_error);
  // {2,!} — char below '0' after comma, maxVal loop never entered
  EXPECT_THROW(RouteConstraint("[a-z]{2,!}"), std::regex_error);
}

TEST(RouteConstraintTest, MalformedQuantifierTruncatedAfterBrace) {
  // '{' at end of pattern — pos goes past size immediately
  EXPECT_THROW(RouteConstraint("[a-z]{"), std::regex_error);
}

TEST(RouteConstraintTest, MalformedQuantifierTruncatedAfterComma) {
  // '{2,' at end of pattern — comma found but nothing after
  EXPECT_THROW(RouteConstraint("[a-z]{2,"), std::regex_error);
}

// ============================================================================
// Backtracking inner loop exits due to end-of-string (coverage: line 103 False branch)
// ============================================================================

TEST(RouteConstraintTest, BacktrackInnerLoopHitsEndOfString) {
  // Pattern [a-z]+[a-z]+ with value "ab": first atom greedily takes "ab",
  // backtracks to "a", second atom matches "b" and hits end of string.
  auto rc = RouteConstraint("[a-z]+[a-z]+");

  EXPECT_TRUE(Matches(rc, "ab"));
  EXPECT_TRUE(Matches(rc, "abc"));
  EXPECT_FALSE(Matches(rc, "a"));  // can't split 1 char into two +
  EXPECT_FALSE(Matches(rc, ""));
}

// ============================================================================
// Same matches as std::regex, whether the fast matcher supports the pattern or not
// ============================================================================

TEST(RouteConstraintTest, MatchesTheSameValuesAsStdRegex) {
  static constexpr const char* kPatterns[]{
      // several ways to share the value between the characters and classes
      R"([a-z]+b)",
      R"([a-z]*[0-9]{2,3}a?)",
      R"(a{2,}b{0,1})",
      R"(a*a{1,2}[ab]*b)",
      R"(.*a.*b?)",
      R"(.?.{2}a{0})",
      // shorthands and special characters of the classes
      R"(\S+)",
      R"(\s)",
      R"([\s]+)",
      R"(\W\D)",
      R"([\w-]+)",
      R"([-a]+)",
      R"([a\-z]+)",
      R"([+--]+)",
      R"([^\d]+)",
      R"([\D]+)",
      R"([\W_]+)",
      R"([^\S]+)",
      R"([^]+)",
      R"([]a*)",
      // lazy quantifiers and anchors
      R"(\d+?)",
      R"([0-9]*?a)",
      R"(a??b)",
      R"(a{2}?)",
      R"(^a+$)",
      R"(^$)",
      R"(a$b)",
      R"(a^b)",
      R"(^a|b$)",
      // escapes
      R"(a\.b)",
      R"(\t)",
      R"([\t\n-\r]+)",
      R"(\n)",
      R"(\x41)",
      R"(\u0041)",
      R"(\bab)",
      R"([a-\x7A]+)",
      // std::regex
      R"([[:alpha:]]+)",
      R"((a|b)+)",
      R"((a|aa)b?)",
      R"((?=a)\w+)",
      R"((a)\1b?)",
      // refused by some standard libraries
      R"([\w-~]+)",
      R"([a-\d]+)",
      R"([.-[:]+)",
      R"(a{2}{3})",
      R"(a+??)",
  };
  static constexpr std::string_view kValues[]{
      "",   "1",  "123", "123?", "12a", "a",  "aa", "aaa", "aab", "ab", "b",  "a.b", "a]b",   "\t",    "t",    "\n",
      "\f", "\v", " ",   "n",    "A",   "D",  "W",  "S",   "_",   "-",  "+,", ":",   "alpha", "x41",   "bab",  "z-",
      "!?", "a1", "é",   "a-z",  "\\",  "a]", "1?", "~",   "zz",  "z",  "x",  "7",   "7A",    "u0041", "aabb", "aa?",
  };
  for (const char* pattern : kPatterns) {
    std::regex regex;
    try {
      regex.assign(pattern);
    } catch (const std::regex_error&) {
      // Not supported by this standard library
      EXPECT_THROW(RouteConstraint{pattern}, std::regex_error) << pattern;
      continue;
    }
    const RouteConstraint rc(pattern);
    for (const std::string_view value : kValues) {
      EXPECT_EQ(Matches(rc, value), std::regex_match(value.begin(), value.end(), regex)) << pattern << " / " << value;
    }
  }
}

// The time to match must not explode with the size of a value chosen by a client.
TEST(RouteConstraintTest, LongValuesWithManyWaysToMatch) {
  const auto rc = RouteConstraint("[a-z0-9]+[a-z0-9-]*[a-z0-9]+.*a.*[a-z0-9]{1,5000}");
  std::string value(20000, 'a');
  EXPECT_TRUE(Matches(rc, value));
  value.push_back('!');
  EXPECT_FALSE(Matches(rc, value));
}

#ifndef AERONET_WINDOWS  // std::regex gives up after millions of steps, slow in Debug
TEST(RouteConstraintTest, NestedQuantifiersDoNotTakeAnExponentialTime) {
  const auto rc = RouteConstraint("(a+)+b");
  EXPECT_TRUE(Matches(rc, "aaab"));
  EXPECT_FALSE(Matches(rc, std::string(64UL, 'a')));
}
#endif

#ifdef __GLIBCXX__
// The stack used must not grow with the size of the value either: by default, std::regex recurses for each character.
TEST(RouteConstraintTest, LongValuesDoNotOverflowTheStack) {
  const auto rc = RouteConstraint("(a|b)+");
  EXPECT_TRUE(Matches(rc, std::string(100000UL, 'a')));
}

// The size of a value is limited where std::regex can only recurse.
TEST(RouteConstraintTest, BackReferencesLimitTheSizeOfTheValue) {
  const auto rc = RouteConstraint(R"((a+)-\1)");
  const std::string part(63, 'a');
  EXPECT_TRUE(Matches(rc, part + '-' + part));
  EXPECT_FALSE(Matches(rc, part + "a-" + part + 'a'));
}
#endif

TEST(RouteConstraintTest, NulCharacterOfAPatternIsNotIgnored) {
  using namespace std::string_view_literals;
  for (const std::string_view pattern : {"a\0b"sv, "a[\0]b"sv}) {
    try {
      const auto rc = RouteConstraint(pattern);
      EXPECT_TRUE(Matches(rc, "a\0b"sv));
      EXPECT_FALSE(Matches(rc, "ab"));
    } catch (const std::regex_error&) {
      // Not supported by this standard library
      EXPECT_THROW(std::regex(pattern.data(), pattern.size()), std::regex_error) << pattern;
    }
  }
}

TEST(RouteConstraintTest, UnescapedClosingBracketAndBraceAreLiteral) {
  EXPECT_TRUE(Matches(RouteConstraint("a]b"), "a]b"));
  EXPECT_TRUE(Matches(RouteConstraint("a}b"), "a}b"));
}

TEST(RouteConstraintTest, InvalidPatternsThrow) {
  for (const char* pattern :
       {"[[", "[\\d", "a{2", "[z-a]", "a{3,2}", "a{,2}", "a{}", "a{4294967297}", "a{1,4294967297}", "*a", "+", "?"}) {
    EXPECT_THROW(RouteConstraint{pattern}, std::regex_error) << pattern;
  }
}

}  // namespace
}  // namespace aeronet
