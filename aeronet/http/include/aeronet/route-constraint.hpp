#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/object-array-pool.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {

// Compiled constraint for a route parameter: a regular expression (ECMAScript) that the whole value has to match.
// Supports two tiers: a fast matcher for the sequences of characters and character classes with repetitions (e.g.
// [0-9]+, [a-zA-Z_-]*, .{3,8}, \d+), in a time linear in the size of the value, and a std::regex fallback for the
// others (alternation, groups, assertions, back-references...), which also reports the invalid ones. Both match the
// same values, except that a '{' which starts no quantifier is a literal character. A default-constructed
// RouteConstraint is "unconstrained" and always matches.
class RouteConstraint {
 public:
  RouteConstraint() noexcept;

  // Compile a constraint pattern. Throws std::regex_error when the pattern is invalid.
  // An empty pattern is treated as unconstrained.
  explicit RouteConstraint(std::string_view pattern);

  // Compile a constraint pattern and persist its source string into the provided char storage.
  // This is used when the incoming pattern view does not outlive the compiled constraint.
  RouteConstraint(std::string_view pattern, ObjectArrayPool<char>& charStorage);

  RouteConstraint(const RouteConstraint& other) = delete;
  RouteConstraint& operator=(const RouteConstraint& other) = delete;

  RouteConstraint(RouteConstraint&&) noexcept;
  RouteConstraint& operator=(RouteConstraint&&) noexcept;

  ~RouteConstraint();

  // Test whether a captured parameter value satisfies this constraint.
  // Returns true if unconstrained (no pattern). 'scratch' is a buffer reused by the calls.
  [[nodiscard]] bool matches(std::string_view value, vector<uint32_t>& scratch) const;

  // True if this constraint has no pattern (always matches).
  [[nodiscard]] bool empty() const noexcept { return _kind == Kind::Empty; }

  // Access the original pattern string (empty if unconstrained).
  [[nodiscard]] std::string_view pattern() const noexcept { return _patternStr; }

 private:
  // A set of characters.
  struct CharClass {
    [[nodiscard]] bool contains(char ch) const noexcept {
      const auto byte = static_cast<uint8_t>(ch);
      return ((bits[byte / 64U] >> (byte % 64U)) & 1U) != 0;
    }

    void add(char first, char last) noexcept;
    void add(const CharClass& other) noexcept;
    void negate() noexcept;

    uint64_t bits[4]{};
  };

  struct Atom {
    CharClass charClass;
    uint32_t minRep{1};
    uint32_t maxRep{1};
  };

  struct FastPattern {
    [[nodiscard]] bool matches(std::string_view value, vector<uint32_t>& scratch) const;

    // matches() for the values that do not match when each atom takes as many characters as it can.
    [[nodiscard]] AERONET_NOINLINE bool matchesAnyWay(std::string_view value, vector<uint32_t>& reachable) const;

    vector<Atom> atoms;

    using trivially_relocatable = amc::is_trivially_relocatable<decltype(atoms)>::type;
  };

  struct RegexImpl;

  enum class Kind : uint8_t { Empty, Fast, Regex };

  // The parsers of the fast matcher return false for what it does not support, or an invalid pattern: std::regex tells.
  // 'pos' is moved after what they parse.

  // Parse a character class, 'pos' following its '['.
  static bool ParseCharClass(std::string_view pattern, std::size_t& pos, CharClass& charClass);
  // Parse the quantifier of 'atom', if any.
  static bool ParseQuantifier(std::string_view pattern, std::size_t& pos, Atom& atom);
  static bool TryCompileFast(std::string_view pattern, FastPattern& fast);

  // Parse the escape sequence whose '\' precedes 'pos': 'literal' is its character, or null for a shorthand (such as
  // \d), added to 'charClass'.
  static bool ParseEscape(std::string_view pattern, std::size_t& pos, CharClass& charClass, char& literal);

  void initializeCompiledState(std::string_view pattern);

  Kind _kind{Kind::Empty};
  std::string_view _patternStr;
  FastPattern _fastPattern;
  std::unique_ptr<RegexImpl> _regexImpl;

 public:
  using trivially_relocatable = std::bool_constant<amc::is_trivially_relocatable_v<FastPattern> &&
                                                   amc::is_trivially_relocatable_v<decltype(_regexImpl)>>;
};

}  // namespace aeronet
