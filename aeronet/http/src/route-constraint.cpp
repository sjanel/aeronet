#include "aeronet/route-constraint.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <regex>
#include <string_view>
#include <system_error>

#include "aeronet/cctype.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/object-array-pool.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/vector.hpp"

#ifndef __GLIBCXX__
#include "aeronet/log.hpp"
#endif

namespace aeronet {

namespace {

// The longest value matched against a constraint with a back-reference: std::regex recurses for each of its characters,
// on a thread stack of 128 KiB with musl.
[[maybe_unused]] constexpr std::size_t kMaxBackReferenceValueSize = 128;

}  // namespace

void RouteConstraint::CharClass::add(char first, char last) noexcept {
  assert(first <= last);
  for (char ch = first;; ++ch) {
    const auto byte = static_cast<uint8_t>(ch);
    bits[byte / 64U] |= uint64_t{1} << (byte % 64U);
    if (ch == last) {
      break;
    }
  }
}

void RouteConstraint::CharClass::add(const CharClass& other) noexcept {
  std::ranges::transform(bits, other.bits, bits, std::bit_or{});
}

void RouteConstraint::CharClass::negate() noexcept { std::ranges::transform(bits, bits, std::bit_not{}); }

bool RouteConstraint::FastPattern::matches(std::string_view value, vector<uint32_t>& scratch) const {
  // Each atom takes all the characters it can: enough for most patterns.
  std::size_t pos = 0;
  bool hasOtherWays = false;  // an atom could take fewer characters
  for (const Atom& atom : atoms) {
    const std::size_t maxCount = std::min(value.size() - pos, static_cast<std::size_t>(atom.maxRep));
    std::size_t count = 0;
    while (count < maxCount && atom.charClass.contains(value[pos + count])) {
      ++count;
    }
    if (count < atom.minRep) {
      return hasOtherWays && matchesAnyWay(value, scratch);
    }
    hasOtherWays = hasOtherWays || count > atom.minRep;
    pos += count;
  }
  return pos == value.size() || (hasOtherWays && matchesAnyWay(value, scratch));
}

bool RouteConstraint::FastPattern::matchesAnyWay(std::string_view value, vector<uint32_t>& reachable) const {
  // The positions of the value reached after each atom, whatever the way, as sorted disjoint intervals [first, last]:
  // each atom takes a time linear in the size of the value, whereas backtracking would try all the ways.
  const auto valueSize = static_cast<uint32_t>(value.size());
  reachable.assign(2U, 0U);
  for (const Atom& atom : atoms) {
    const uint32_t nbPrevious = reachable.size();
    uint32_t runEnd = 0;  // the end of the last characters found in the class, shared by the starts before it
    for (uint32_t idx = 0; idx < nbPrevious; idx += 2U) {
      const uint32_t lastStart = reachable[idx + 1U];
      const auto maxEnd = static_cast<uint32_t>(std::min(uint64_t{valueSize}, uint64_t{lastStart} + atom.maxRep));
      for (uint32_t start = reachable[idx]; start <= lastStart; start = runEnd + 1U) {
        runEnd = std::max(runEnd, start);
        while (runEnd < maxEnd && atom.charClass.contains(value[runEnd])) {
          ++runEnd;
        }
        if (runEnd - start < atom.minRep) {
          continue;
        }
        // The starts up to the end of the run reach contiguous positions.
        const uint32_t first = start + atom.minRep;
        const auto last = static_cast<uint32_t>(
            std::min(uint64_t{runEnd}, uint64_t{std::min(lastStart, runEnd - atom.minRep)} + atom.maxRep));
        if (reachable.size() != nbPrevious && first <= reachable.back() + 1U) {
          reachable.back() = last;
        } else {
          reachable.push_back(first);
          reachable.push_back(last);
        }
      }
    }
    reachable.erase(reachable.begin(), reachable.begin() + nbPrevious);
    if (reachable.empty()) {
      return false;
    }
  }
  return reachable.back() == valueSize;
}

bool RouteConstraint::ParseEscape(std::string_view pattern, std::size_t& pos, CharClass& charClass, char& literal) {
  literal = '\0';
  if (pos == pattern.size()) {
    return false;
  }
  const char ch = pattern[pos];
  ++pos;

  CharClass shorthand;
  switch (tolower(ch)) {
    case 'd':
      shorthand.add('0', '9');
      break;
    case 'w':
      shorthand.add('a', 'z');
      shorthand.add('A', 'Z');
      shorthand.add('0', '9');
      shorthand.add('_', '_');
      break;
    case 's':
      shorthand.add(' ', ' ');
      shorthand.add('\t', '\r');
      break;
    default: {
      static constexpr std::string_view kControlEscapes = "tnvfr";  // in the order of their characters, from '\t'
      if (const std::size_t controlPos = kControlEscapes.find(ch); controlPos != std::string_view::npos) {
        literal = static_cast<char>('\t' + static_cast<int>(controlPos));
        return true;
      }
      literal = ch;
      return ch != '\0' && !isalnum(ch);  // others: code points, assertions, back-references
    }
  }
  if (ch != tolower(ch)) {
    shorthand.negate();  // \D, \W and \S
  }
  charClass.add(shorthand);
  return true;
}

bool RouteConstraint::ParseCharClass(std::string_view pattern, std::size_t& pos, CharClass& charClass) {
  // Parse a character, or a shorthand (then added to the class, 'ch' being null).
  const auto parseChar = [pattern, &pos, &charClass](char& ch) {
    ch = pattern[pos];
    ++pos;
    if (ch == '\\') {
      return ParseEscape(pattern, pos, charClass, ch);
    }
    if (ch == '[' && pos != pattern.size()) {
      return !std::string_view(":.=").contains(pattern[pos]);  // the start of a POSIX class, such as [:alpha:]
    }
    return ch != '\0';
  };

  const bool negated = pattern.substr(pos).starts_with('^');
  if (negated) {
    ++pos;
  }

  while (pos < pattern.size() && pattern[pos] != ']') {
    char first;
    if (!parseChar(first)) {
      return false;
    }
    char last = first;
    if (pos + 1U < pattern.size() && pattern[pos] == '-' && pattern[pos + 1U] != ']') {
      ++pos;
      if (first == '\0' || !parseChar(last) || last == '\0') {
        return false;  // a shorthand cannot bound a range
      }
      if (last < first) {
        throw std::regex_error(std::regex_constants::error_range);  // libc++ accepts it
      }
    }
    if (first != '\0') {
      charClass.add(first, last);
    }
  }

  if (pos == pattern.size()) {
    return false;  // unterminated
  }
  ++pos;  // consume ']'
  if (negated) {
    charClass.negate();
  }
  return true;
}

bool RouteConstraint::ParseQuantifier(std::string_view pattern, std::size_t& pos, Atom& atom) {
  static constexpr uint32_t kUnbounded = std::numeric_limits<uint32_t>::max();

  if (pos == pattern.size()) {
    return true;
  }

  switch (pattern[pos]) {
    case '+':
      atom.maxRep = kUnbounded;
      break;
    case '*':
      atom.minRep = 0;
      atom.maxRep = kUnbounded;
      break;
    case '?':
      atom.minRep = 0;
      break;
    case '{': {
      // {n}, {n,} or {n,m}
      const char* const pEnd = pattern.data() + pattern.size();
      auto [ptr, err] = std::from_chars(pattern.data() + pos + 1U, pEnd, atom.minRep);
      if (err != std::errc{} || ptr == pEnd) {
        return false;
      }
      atom.maxRep = atom.minRep;
      if (*ptr == ',') {
        ++ptr;
        atom.maxRep = kUnbounded;
        if (ptr != pEnd && *ptr != '}') {
          const auto maxRes = std::from_chars(ptr, pEnd, atom.maxRep);
          if (maxRes.ec != std::errc{} || atom.maxRep < atom.minRep) {
            return false;
          }
          ptr = maxRes.ptr;
        }
      }
      if (ptr == pEnd || *ptr != '}') {
        return false;
      }
      pos = static_cast<std::size_t>(ptr - pattern.data());
      break;
    }
    default:
      return true;
  }
  ++pos;
  if (pos < pattern.size() && pattern[pos] == '?') {
    ++pos;  // lazy: the same values match as a whole
  }
  return true;
}

bool RouteConstraint::TryCompileFast(std::string_view pattern, FastPattern& fast) {
  // The whole value has to match: the anchors around the pattern change nothing.
  std::size_t pos = pattern.starts_with('^') ? 1U : 0U;

  while (pos < pattern.size()) {
    Atom atom;
    char literal = pattern[pos];
    ++pos;

    switch (literal) {
      case '[':
        literal = '\0';
        if (!ParseCharClass(pattern, pos, atom.charClass)) {
          return false;
        }
        break;
      case '.':
        // Matches any character except \n and \r (standard ECMAScript dot behavior)
        literal = '\0';
        atom.charClass.add('\n', '\n');
        atom.charClass.add('\r', '\r');
        atom.charClass.negate();
        break;
      case '\\':
        if (!ParseEscape(pattern, pos, atom.charClass, literal)) {
          return false;
        }
        break;
      case '$':
        return pos == pattern.size();
      case '\0':
        [[fallthrough]];
      case '(':
        [[fallthrough]];
      case '|':
        [[fallthrough]];
      case ')':
        [[fallthrough]];
      case '^':
        [[fallthrough]];
      // A quantifier not following an atom
      case '+':
        [[fallthrough]];
      case '*':
        [[fallthrough]];
      case '?':
        return false;
      case '{':
        if (pos < pattern.size() && isdigit(pattern[pos])) {
          return false;
        }
        break;  // a literal brace otherwise
      default:
        break;
    }
    if (literal != '\0') {
      atom.charClass.add(literal, literal);
    }

    if (!ParseQuantifier(pattern, pos, atom)) {
      return false;
    }

    fast.atoms.push_back(atom);
  }

  return true;
}

struct RouteConstraint::RegexImpl {
  explicit RegexImpl(std::string_view pattern) {
    static constexpr auto kFlags = std::regex::optimize | std::regex::ECMAScript;
#ifdef __GLIBCXX__
    try {
      // The default matcher of libstdc++ recurses for each character of the value, and can take an exponential time.
      regex.assign(pattern.data(), pattern.size(), kFlags | std::regex_constants::__polynomial);
      return;
    } catch (const std::regex_error& ex) {
      if (ex.code() != std::regex_constants::error_complexity) {
        throw;
      }
      maxValueSize = kMaxBackReferenceValueSize;  // not supported by this mode
    }
#endif
    regex.assign(pattern.data(), pattern.size(), kFlags);
  }

  [[nodiscard]] bool matches(std::string_view value) const {
    if (value.size() > maxValueSize) {
      return false;
    }
#ifdef __GLIBCXX__
    return std::regex_match(value.begin(), value.end(), regex);
#else
    try {
      return std::regex_match(value.begin(), value.end(), regex);
    } catch (const std::regex_error& ex) {
      log::debug("A path parameter of {} bytes is too complex to match its constraint: {}", value.size(), ex.what());
      return false;
    }
#endif
  }

  std::regex regex;
  std::size_t maxValueSize{std::numeric_limits<std::size_t>::max()};
};

RouteConstraint::RouteConstraint() noexcept = default;

RouteConstraint::RouteConstraint(std::string_view pattern) : _patternStr(pattern) { initializeCompiledState(pattern); }

RouteConstraint::RouteConstraint(std::string_view pattern, ObjectArrayPool<char>& charStorage) {
  initializeCompiledState(pattern);

  if (pattern.empty()) {
    return;
  }

  char* pDes = charStorage.allocateAndDefaultConstruct(pattern.size());
  Copy(pattern, pDes);
  _patternStr = {pDes, pattern.size()};
}

void RouteConstraint::initializeCompiledState(std::string_view pattern) {
  if (pattern.empty()) {
    return;
  }

  if (TryCompileFast(pattern, _fastPattern)) {
    _kind = Kind::Fast;
    return;
  }

  _fastPattern = {};
  _kind = Kind::Regex;
  _regexImpl = std::make_unique<RegexImpl>(pattern);
}

RouteConstraint::RouteConstraint(RouteConstraint&&) noexcept = default;
RouteConstraint& RouteConstraint::operator=(RouteConstraint&&) noexcept = default;
RouteConstraint::~RouteConstraint() = default;

bool RouteConstraint::matches(std::string_view value, vector<uint32_t>& scratch) const {
  switch (_kind) {
    case Kind::Fast:
      return _fastPattern.matches(value, scratch);
    case Kind::Regex:
      assert(_regexImpl);
      return _regexImpl->matches(value);
    default:
      assert(_kind == Kind::Empty);
      return true;
  }
}

}  // namespace aeronet
