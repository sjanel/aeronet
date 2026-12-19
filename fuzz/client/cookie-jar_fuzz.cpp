#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {
namespace {

using std::chrono::seconds;

// ---- The reference: the cookie store of RFC 6265bis (draft 22), with the documented choices of CookieJar

// The longest lifetime of a cookie (RFC 6265bis §5.5).
constexpr int64_t kMaxAgeSeconds = 400LL * 86400;

// Longest canonical host name (RFC 1035): CookieJar gives no cookie to a longer host.
constexpr std::size_t kMaxHostSize = 255;

// The second-level labels under which the country-code top-level domains register names: CookieJar estimates the
// public suffixes with them, without the public suffix list.
constexpr std::string_view kCountryCodeSecondLevels[]{
    "ac", "ad", "co", "com", "ed", "edu", "go", "gov", "gr", "lg", "mil", "ne", "net", "or", "org",
};

bool IsDigit(char ch) { return ch >= '0' && ch <= '9'; }

std::string LowerCase(std::string_view str) {
  std::string out(str);
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return out;
}

bool StartsWithIgnoreCase(std::string_view str, std::string_view lowerPrefix) {
  return str.size() >= lowerPrefix.size() && LowerCase(str.substr(0, lowerPrefix.size())) == lowerPrefix;
}

// Without the leading and trailing WSP (SP and HTAB).
std::string_view TrimWsp(std::string_view str) {
  while (!str.empty() && (str.front() == ' ' || str.front() == '\t')) {
    str.remove_prefix(1);
  }
  while (!str.empty() && (str.back() == ' ' || str.back() == '\t')) {
    str.remove_suffix(1);
  }
  return str;
}

std::vector<std::string_view> Labels(std::string_view name) {
  std::vector<std::string_view> labels;
  for (std::size_t pos = 0;;) {
    const std::size_t dot = name.find('.', pos);
    labels.push_back(name.substr(pos, dot - pos));
    if (dot == std::string_view::npos) {
      return labels;
    }
    pos = dot + 1;
  }
}

// An IPv6 address has colons. As no top-level domain is numeric, a last label of digits makes an IPv4 address.
bool IsIpAddress(std::string_view host) {
  if (host.contains(':')) {
    return true;
  }
  const std::string_view name = host.ends_with('.') ? host.substr(0, host.size() - 1) : host;
  const std::string_view lastLabel = Labels(name).back();
  return !lastLabel.empty() && std::ranges::all_of(lastLabel, IsDigit);
}

// The registrable domain of the lower-case 'host', estimated as CookieJar documents it: the top-level label is a public
// suffix, and so are the two last labels when the top-level one has two letters and the second-level one is a
// country-code second level. The registrable domain is the public suffix with the label before it, which cannot be
// empty. Empty when 'host' is a public suffix. An IP address is its own registrable domain.
std::string_view RegistrableDomain(std::string_view host) {
  if (IsIpAddress(host)) {
    return host;
  }
  const std::string_view name = host.ends_with('.') ? host.substr(0, host.size() - 1) : host;
  const std::vector<std::string_view> labels = Labels(name);
  const std::size_t nbLabels = labels.size();
  const std::size_t suffixLabels = nbLabels >= 2 && labels.back().size() == 2 &&
                                           std::ranges::contains(kCountryCodeSecondLevels, labels[nbLabels - 2])
                                       ? 2U
                                       : 1U;
  if (nbLabels <= suffixLabels || labels.back().empty() || labels[nbLabels - 1 - suffixLabels].empty()) {
    return {};
  }
  return host.substr(static_cast<std::size_t>(labels[nbLabels - 1 - suffixLabels].data() - host.data()));
}

bool IsPublicSuffix(std::string_view domain) { return RegistrableDomain(domain).empty(); }

// The cookies of a registrable domain share a limit, and the same-site cookies are the ones of the same registrable
// domain (a public suffix only has host-only cookies, its own).
std::string_view SiteOf(std::string_view domain) {
  const std::string_view registrableDomain = RegistrableDomain(domain);
  return registrableDomain.empty() ? domain : registrableDomain;
}

// Loopback hosts are secure contexts, as https URLs.
bool IsLoopbackHost(std::string_view host) {
  return host == "localhost" || host.ends_with(".localhost") || host == "::1" ||
         (host.starts_with("127.") && IsIpAddress(host));
}

// §5.1.3.
bool DomainMatch(std::string_view str, std::string_view domain) {
  return str == domain || (str.size() > domain.size() && str.ends_with(domain) &&
                           str[str.size() - domain.size() - 1] == '.' && !IsIpAddress(str));
}

// §5.1.4.
bool PathMatch(std::string_view requestPath, std::string_view cookiePath) {
  return requestPath == cookiePath || (requestPath.starts_with(cookiePath) && cookiePath.ends_with('/')) ||
         (requestPath.starts_with(cookiePath) && requestPath[cookiePath.size()] == '/');
}

// §5.1.4.
std::string_view DefaultPath(std::string_view uriPath) {
  if (!uriPath.starts_with('/') || std::ranges::count(uriPath, '/') <= 1) {
    return "/";
  }
  return uriPath.substr(0, uriPath.rfind('/'));
}

// ---- Dates (§5.1.1)

bool IsDateDelimiter(char ch) {
  const auto byte = static_cast<unsigned char>(ch);
  return byte == 0x09 || (byte >= 0x20 && byte <= 0x2F) || (byte >= 0x3B && byte <= 0x40) ||
         (byte >= 0x5B && byte <= 0x60) || (byte >= 0x7B && byte <= 0x7E);
}

std::size_t NbLeadingDigits(std::string_view token) {
  return static_cast<std::size_t>(std::ranges::find_if_not(token, IsDigit) - token.begin());
}

int64_t Number(std::string_view digits) {
  int64_t value = 0;
  for (const char ch : digits) {
    value = (value * 10) + (ch - '0');
  }
  return value;
}

// 'minDigits' to 'maxDigits' digits, then nothing or a non-digit: their number, -1 if 'token' does not start so.
int64_t LeadingNumber(std::string_view token, std::size_t minDigits, std::size_t maxDigits) {
  const std::size_t nbDigits = NbLeadingDigits(token);
  return nbDigits < minDigits || nbDigits > maxDigits ? -1 : Number(token.substr(0, nbDigits));
}

// time = hms-time [ non-digit *OCTET ], hms-time = time-field ":" time-field ":" time-field, time-field = 1*2DIGIT.
bool MatchTime(std::string_view token, int64_t (&fields)[3]) {
  std::size_t pos = 0;
  for (std::size_t fieldIdx = 0; fieldIdx < 3; ++fieldIdx) {
    const std::size_t nbDigits = NbLeadingDigits(token.substr(pos));
    if (nbDigits < 1 || nbDigits > 2) {
      return false;
    }
    fields[fieldIdx] = Number(token.substr(pos, nbDigits));
    pos += nbDigits;
    if (fieldIdx < 2) {
      if (pos == token.size() || token[pos] != ':') {
        return false;
      }
      ++pos;
    }
  }
  return true;
}

// 1 to 12 for a token starting with a month abbreviation, any case, else 0.
int64_t MatchMonth(std::string_view token) {
  static constexpr std::string_view kMonths[]{"jan", "feb", "mar", "apr", "may", "jun",
                                              "jul", "aug", "sep", "oct", "nov", "dec"};
  if (token.size() < 3) {
    return 0;
  }
  const auto it = std::ranges::find(kMonths, LowerCase(token.substr(0, 3)));
  return it == std::ranges::end(kMonths) ? 0 : (it - std::ranges::begin(kMonths)) + 1;
}

bool IsLeapYear(int64_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }

int64_t DaysInMonth(int64_t year, int64_t month) {
  static constexpr int64_t kDays[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return month == 2 && IsLeapYear(year) ? 29 : kDays[month - 1];
}

// Days since 1970-01-01 of a date of the proleptic Gregorian calendar.
int64_t DaysFromCivil(int64_t year, int64_t month, int64_t day) {
  year -= month <= 2 ? 1 : 0;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const int64_t yearOfEra = year - (era * 400);
  const int64_t dayOfYear = ((153 * (month > 2 ? month - 3 : month + 9)) + 2) / 5 + day - 1;
  const int64_t dayOfEra = (yearOfEra * 365) + (yearOfEra / 4) - (yearOfEra / 100) + dayOfYear;
  return (era * 146097) + dayOfEra - 719468;
}

struct CivilDate {
  int64_t year;
  int64_t month;
  int64_t day;
};

CivilDate CivilFromDays(int64_t days) {
  days += 719468;
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const int64_t dayOfEra = days - (era * 146097);
  const int64_t yearOfEra = (dayOfEra - (dayOfEra / 1460) + (dayOfEra / 36524) - (dayOfEra / 146096)) / 365;
  const int64_t dayOfYear = dayOfEra - ((365 * yearOfEra) + (yearOfEra / 4) - (yearOfEra / 100));
  const int64_t monthIdx = ((5 * dayOfYear) + 2) / 153;
  const int64_t month = monthIdx < 10 ? monthIdx + 3 : monthIdx - 9;
  return {(yearOfEra + (era * 400)) + (month <= 2 ? 1 : 0), month, dayOfYear - (((153 * monthIdx) + 2) / 5) + 1};
}

// The seconds since the epoch of a cookie-date, false when it fails to parse.
bool ParseCookieDate(std::string_view value, int64_t& date) {
  bool foundTime = false;
  bool foundDay = false;
  bool foundMonth = false;
  bool foundYear = false;
  int64_t hms[3]{};
  int64_t day = 0;
  int64_t month = 0;
  int64_t year = 0;
  for (std::size_t pos = 0; pos < value.size();) {
    if (IsDateDelimiter(value[pos])) {
      ++pos;
      continue;
    }
    std::size_t end = pos;
    while (end < value.size() && !IsDateDelimiter(value[end])) {
      ++end;
    }
    const std::string_view token = value.substr(pos, end - pos);
    pos = end;
    int64_t fields[3];
    if (!foundTime && MatchTime(token, fields)) {
      foundTime = true;
      std::ranges::copy(fields, hms);
      continue;
    }
    if (!foundDay) {
      if (const int64_t number = LeadingNumber(token, 1, 2); number >= 0) {
        foundDay = true;
        day = number;
        continue;
      }
    }
    if (!foundMonth) {
      if (const int64_t number = MatchMonth(token); number != 0) {
        foundMonth = true;
        month = number;
        continue;
      }
    }
    if (!foundYear) {
      if (const int64_t number = LeadingNumber(token, 2, 4); number >= 0) {
        foundYear = true;
        year = number;
      }
    }
  }
  if (year >= 70 && year <= 99) {
    year += 1900;
  } else if (year >= 0 && year <= 69) {
    year += 2000;
  }
  if (!foundTime || !foundDay || !foundMonth || !foundYear || day < 1 || day > 31 || year < 1601 || hms[0] > 23 ||
      hms[1] > 59 || hms[2] > 59 || day > DaysInMonth(year, month)) {
    return false;
  }
  date = (DaysFromCivil(year, month, day) * 86400) + (hms[0] * 3600) + (hms[1] * 60) + hms[2];
  return true;
}

// The expiry-time of an Expires attribute of 'date' (§5.6.1): not beyond the longest lifetime.
SysTimePoint ExpiresExpiry(int64_t date, SysTimePoint now) {
  const SysTimePoint limit = now + seconds{kMaxAgeSeconds};
  // Beyond the time points of nanoseconds: far in the future, or in the past.
  if (date >= 9'000'000'000) {
    return limit;
  }
  if (date <= -9'000'000'000) {
    return SysTimePoint::min();
  }
  const SysTimePoint expiry{seconds{date}};
  return expiry > limit ? limit : expiry;
}

// The expiry-time of a Max-Age attribute (§5.6.2), false when the attribute is ignored.
bool MaxAgeExpiry(std::string_view value, SysTimePoint now, SysTimePoint& expiry) {
  const bool negative = value.starts_with('-');
  const std::string_view digits = value.substr(negative ? 1U : 0U);
  if (digits.empty() || !std::ranges::all_of(digits, IsDigit)) {
    return false;
  }
  int64_t delta = 0;
  for (const char ch : digits) {
    delta = std::min((delta * 10) + (ch - '0'), kMaxAgeSeconds + 1);
  }
  expiry = negative || delta == 0 ? SysTimePoint::min() : now + seconds{std::min(delta, kMaxAgeSeconds)};
  return true;
}

// ---- The cookie store (§5.6 to §5.8)

// A cookie as CookieJar::forEach() shows it.
struct StoredCookie {
  auto operator<=>(const StoredCookie&) const = default;

  std::string name;
  std::string value;
  std::string domain;
  std::string path;
  SysTimePoint expiry;
  bool hostOnly;
  bool secure;
  bool httpOnly;
  CookieSameSite sameSite;
};

std::string ToString(const StoredCookie& cookie) {
  return "{" + cookie.name + "=" + cookie.value + " domain=" + cookie.domain + " path=" + cookie.path +
         " expiry=" + std::to_string(cookie.expiry.time_since_epoch().count()) +
         " hostOnly=" + std::to_string(static_cast<int>(cookie.hostOnly)) +
         " secure=" + std::to_string(static_cast<int>(cookie.secure)) +
         " httpOnly=" + std::to_string(static_cast<int>(cookie.httpOnly)) +
         " sameSite=" + std::to_string(static_cast<int>(cookie.sameSite)) + "}";
}

std::string ToString(const std::vector<StoredCookie>& cookies) {
  std::string out;
  for (const StoredCookie& cookie : cookies) {
    out += ToString(cookie) + "\n";
  }
  return out;
}

// The URL of a request: its host as written (without the brackets of an IPv6 address), its path.
struct RequestUrl {
  std::string host;
  std::string path;  // "/" for an empty path
  bool https;
};

// A cookie-av of a received cookie (§5.6), the fields of the attribute-list that §5.7 uses.
struct ReceivedCookie {
  std::string name;
  std::string value;
  SysTimePoint expiry{SysTimePoint::max()};  // of the last Max-Age, else of the last Expires
  std::string domain;                        // of the last Domain attribute
  std::string path;                          // of the last Path attribute
  bool hasDomain{false};
  bool hasPath{false};
  bool secure{false};
  bool httpOnly{false};
  CookieSameSite sameSite{CookieSameSite::Default};
};

// Parses a set-cookie-string (§5.6), false when it is ignored entirely.
bool Receive(std::string_view str, SysTimePoint now, std::string_view defaultPath, ReceivedCookie& out) {
  if (std::ranges::any_of(str, [](char ch) {
        const auto byte = static_cast<unsigned char>(ch);
        return byte <= 0x08 || (byte >= 0x0A && byte <= 0x1F) || byte == 0x7F;
      })) {
    return false;
  }
  const std::size_t semicolon = str.find(';');
  const std::string_view nameValue = str.substr(0, semicolon);
  std::string_view unparsed = semicolon == std::string_view::npos ? std::string_view{} : str.substr(semicolon);
  const std::size_t equal = nameValue.find('=');
  out.name = equal == std::string_view::npos ? std::string_view{} : TrimWsp(nameValue.substr(0, equal));
  out.value = TrimWsp(equal == std::string_view::npos ? nameValue : nameValue.substr(equal + 1));
  if (out.name.size() + out.value.size() > 4096) {
    return false;
  }
  bool hasMaxAge = false;
  bool hasExpires = false;
  SysTimePoint maxAgeExpiry;
  SysTimePoint expiresExpiry;
  while (!unparsed.empty()) {
    unparsed.remove_prefix(1);  // the ';'
    const std::size_t avEnd = unparsed.find(';');
    const std::string_view cookieAv = unparsed.substr(0, avEnd);
    unparsed = avEnd == std::string_view::npos ? std::string_view{} : unparsed.substr(avEnd);
    const std::size_t avEqual = cookieAv.find('=');
    const std::string name = LowerCase(TrimWsp(cookieAv.substr(0, avEqual)));
    const std::string_view value =
        avEqual == std::string_view::npos ? std::string_view{} : TrimWsp(cookieAv.substr(avEqual + 1));
    if (value.size() > 1024) {
      continue;
    }
    if (name == "expires") {
      int64_t date = 0;
      if (ParseCookieDate(value, date)) {
        hasExpires = true;
        expiresExpiry = ExpiresExpiry(date, now);
      }
    } else if (name == "max-age") {
      hasMaxAge = MaxAgeExpiry(value, now, maxAgeExpiry) || hasMaxAge;
    } else if (name == "domain") {
      out.hasDomain = true;
      out.domain = LowerCase(value.starts_with('.') ? value.substr(1) : value);
    } else if (name == "path") {
      out.hasPath = true;
      out.path = value.starts_with('/') ? value : defaultPath;
    } else if (name == "secure") {
      out.secure = true;
    } else if (name == "httponly") {
      out.httpOnly = true;
    } else if (name == "samesite") {
      const std::string enforcement = LowerCase(value);
      out.sameSite = CookieSameSite::Default;
      if (enforcement == "none") {
        out.sameSite = CookieSameSite::None;
      } else if (enforcement == "strict") {
        out.sameSite = CookieSameSite::Strict;
      } else if (enforcement == "lax") {
        out.sameSite = CookieSameSite::Lax;
      }
    }
  }
  if (hasMaxAge) {
    out.expiry = maxAgeExpiry;
  } else if (hasExpires) {
    out.expiry = expiresExpiry;
  }
  return true;
}

class ModelJar {
 public:
  ModelJar(uint32_t maxCookies, uint32_t maxCookiesPerSite)
      : _maxCookies(maxCookies), _maxCookiesPerSite(maxCookiesPerSite) {}

  // §5.7 for a cookie received from 'url', by a response or by a script (the non-HTTP API).
  bool store(const RequestUrl& url, std::string_view str, SysTimePoint now, bool fromScript) {
    evictExpired(now);
    const std::string host = LowerCase(url.host);
    ReceivedCookie received;
    if (host.size() > kMaxHostSize || !Receive(str, now, DefaultPath(url.path), received) ||
        (received.name.empty() && received.value.empty())) {
      return false;
    }
    bool hostOnly = true;
    std::string domain = host;
    if (received.hasDomain) {
      std::string domainAttribute = received.domain;
      if (std::ranges::any_of(domainAttribute, [](char ch) { return static_cast<unsigned char>(ch) >= 0x80; })) {
        return false;
      }
      if (!domainAttribute.empty() && IsPublicSuffix(domainAttribute)) {
        if (domainAttribute != host) {
          return false;
        }
        domainAttribute.clear();
      }
      if (!domainAttribute.empty()) {
        if (!DomainMatch(host, domainAttribute)) {
          return false;
        }
        hostOnly = false;
        domain = std::move(domainAttribute);
      }
    }
    const std::string path = received.hasPath ? received.path : std::string(DefaultPath(url.path));
    const bool secureUrl = url.https || IsLoopbackHost(host);
    if ((received.secure && !secureUrl) || (fromScript && received.httpOnly)) {
      return false;
    }
    // Among the cookies of the same site, as Chrome, the only ones that could be sent with it.
    if (!received.secure && !secureUrl && std::ranges::any_of(_cookies, [&](const StoredCookie& cookie) {
          return cookie.name == received.name && cookie.secure &&
                 (DomainMatch(cookie.domain, domain) || DomainMatch(domain, cookie.domain)) &&
                 PathMatch(path, cookie.path) && SiteOf(cookie.domain) == SiteOf(domain);
        })) {
      return false;
    }
    if ((received.sameSite == CookieSameSite::None && !received.secure) ||
        (StartsWithIgnoreCase(received.name, "__secure-") && !received.secure) ||
        (StartsWithIgnoreCase(received.name, "__host-") &&
         (!received.secure || !hostOnly || !received.hasPath || path != "/")) ||
        (received.name.empty() &&
         (StartsWithIgnoreCase(received.value, "__secure-") || StartsWithIgnoreCase(received.value, "__host-")))) {
      return false;
    }
    const uint64_t stamp = ++_clock;
    uint64_t creation = stamp;
    const auto oldIt = std::ranges::find_if(_cookies, [&](const StoredCookie& cookie) {
      return cookie.name == received.name && cookie.domain == domain && cookie.hostOnly == hostOnly &&
             cookie.path == path;
    });
    if (oldIt != _cookies.end()) {
      if (fromScript && oldIt->httpOnly) {
        return false;
      }
      creation = _creations[static_cast<std::size_t>(oldIt - _cookies.begin())];
      erase(static_cast<std::size_t>(oldIt - _cookies.begin()));
    }
    if (received.expiry <= now) {
      return true;  // expired, so evicted at once
    }
    _cookies.push_back({received.name, received.value, domain, path, received.expiry, hostOnly, received.secure,
                        received.httpOnly, received.sameSite});
    _creations.push_back(creation);
    _lastAccesses.push_back(stamp);
    removeExcess(SiteOf(domain));
    return true;
  }

  // §5.8.3 for a request to 'url', in a same-site context, by the HTTP API or by a script (its HttpOnly cookies
  // hidden).
  std::string retrieve(const RequestUrl& url, SysTimePoint now, bool forScript) {
    evictExpired(now);
    const std::string host = LowerCase(url.host);
    if (host.size() > kMaxHostSize) {
      return {};
    }
    const bool secureUrl = url.https || IsLoopbackHost(host);
    std::vector<std::size_t> list;
    for (std::size_t idx = 0; idx < _cookies.size(); ++idx) {
      const StoredCookie& cookie = _cookies[idx];
      if ((cookie.hostOnly ? host == cookie.domain : DomainMatch(host, cookie.domain)) &&
          PathMatch(url.path, cookie.path) && (!cookie.secure || secureUrl) && (!forScript || !cookie.httpOnly)) {
        list.push_back(idx);
      }
    }
    std::ranges::sort(list, [this](std::size_t lhs, std::size_t rhs) {
      const std::size_t lhsPathSize = _cookies[lhs].path.size();
      const std::size_t rhsPathSize = _cookies[rhs].path.size();
      return lhsPathSize != rhsPathSize ? lhsPathSize > rhsPathSize : _creations[lhs] < _creations[rhs];
    });
    std::string cookieString;
    for (const std::size_t idx : list) {
      if (!cookieString.empty()) {
        cookieString += "; ";
      }
      if (!_cookies[idx].name.empty()) {
        cookieString += _cookies[idx].name + "=";
      }
      cookieString += _cookies[idx].value;
    }
    return cookieString;
  }

  // The cookies not expired at 'now', sorted.
  std::vector<StoredCookie> cookies(SysTimePoint now) {
    evictExpired(now);
    std::vector<StoredCookie> cookies = _cookies;
    std::ranges::sort(cookies);
    return cookies;
  }

  void clear() {
    _cookies.clear();
    _creations.clear();
    _lastAccesses.clear();
  }

 private:
  void erase(std::size_t idx) {
    _cookies.erase(_cookies.begin() + static_cast<std::ptrdiff_t>(idx));
    _creations.erase(_creations.begin() + static_cast<std::ptrdiff_t>(idx));
    _lastAccesses.erase(_lastAccesses.begin() + static_cast<std::ptrdiff_t>(idx));
  }

  void evictExpired(SysTimePoint now) {
    for (std::size_t idx = _cookies.size(); idx-- > 0;) {
      if (_cookies[idx].expiry <= now) {
        erase(idx);
      }
    }
  }

  // Evicts the cookies of 'candidates', in the order of 'before', down to 'maxCount' minus a tenth.
  void evictDownTo(std::vector<std::size_t> candidates, std::size_t maxCount, auto before) {
    if (candidates.size() <= maxCount) {
      return;
    }
    std::ranges::sort(candidates, before);
    candidates.resize(candidates.size() - (maxCount - (maxCount / 10)));
    std::ranges::sort(candidates, std::greater{});
    for (const std::size_t idx : candidates) {
      erase(idx);
    }
  }

  // The excess cookies of the site of a new cookie, the non-secure ones first, then of the whole store: the least
  // recently accessed first (§5.7).
  void removeExcess(std::string_view site) {
    std::vector<std::size_t> siteCookies;
    for (std::size_t idx = 0; idx < _cookies.size(); ++idx) {
      if (SiteOf(_cookies[idx].domain) == site) {
        siteCookies.push_back(idx);
      }
    }
    evictDownTo(std::move(siteCookies), _maxCookiesPerSite, [this](std::size_t lhs, std::size_t rhs) {
      return std::tuple(_cookies[lhs].secure, _lastAccesses[lhs]) <
             std::tuple(_cookies[rhs].secure, _lastAccesses[rhs]);
    });
    std::vector<std::size_t> all(_cookies.size());
    for (std::size_t idx = 0; idx < all.size(); ++idx) {
      all[idx] = idx;
    }
    evictDownTo(std::move(all), _maxCookies,
                [this](std::size_t lhs, std::size_t rhs) { return _lastAccesses[lhs] < _lastAccesses[rhs]; });
  }

  // Parallel vectors: the cookie, its creation-time and last-access-time, as stamps of '_clock'.
  std::vector<StoredCookie> _cookies;
  std::vector<uint64_t> _creations;
  std::vector<uint64_t> _lastAccesses;
  uint64_t _clock{0};
  uint32_t _maxCookies;
  uint32_t _maxCookiesPerSite;
};

std::vector<StoredCookie> CookiesOf(const CookieJar& jar, SysTimePoint now) {
  std::vector<StoredCookie> cookies;
  jar.forEach([&](const Cookie& cookie) {
    if (cookie.expiry > now) {
      cookies.push_back({std::string(cookie.name), std::string(cookie.value), std::string(cookie.domain),
                         std::string(cookie.path), cookie.expiry, cookie.hostOnly, cookie.secure, cookie.httpOnly,
                         cookie.sameSite});
    }
  });
  std::ranges::sort(cookies);
  return cookies;
}

// ---- The inputs

struct HostEntry {
  std::string inUrl;
  std::string host;
};

const std::vector<HostEntry>& Hosts() {
  static const std::vector<HostEntry> kHosts = [] {
    std::vector<HostEntry> hosts;
    for (std::string_view host : {"example.com",
                                  "www.example.com",
                                  "a.www.example.com",
                                  "EXAMPLE.COM",
                                  "Www.Example.Com",
                                  "example.com.",
                                  "www.example.com.",
                                  "example.co.uk",
                                  "www.example.co.uk",
                                  "co.uk",
                                  "uk",
                                  "com",
                                  "localhost",
                                  "app.localhost",
                                  "LocalHost",
                                  "127.0.0.1",
                                  "127.9.9.9",
                                  "192.0.2.1",
                                  "intranet",
                                  "x.intranet",
                                  "github.io",
                                  "a.github.io",
                                  "b.a.github.io",
                                  "ne.jp",
                                  "x.ne.jp",
                                  "y.x.ne.jp",
                                  "a..com",
                                  "..com",
                                  "x..uk",
                                  ".example.com",
                                  "ex%41mple.com"}) {
      hosts.push_back({std::string(host), std::string(host)});
    }
    hosts.push_back({"[::1]", "::1"});
    hosts.push_back({"[2001:DB8::1]", "2001:DB8::1"});
    const std::string longest = std::string(kMaxHostSize - 12, 'h') + ".example.com";
    hosts.push_back({longest, longest});
    hosts.push_back({"h" + longest, "h" + longest});
    return hosts;
  }();
  return kHosts;
}

constexpr std::string_view kSchemes[]{"http", "https", "HTTP", "HTTPS"};
constexpr std::string_view kPaths[]{"",          "/",  "/a", "/a/", "/a/b",  "/a/b/", "/ab",    "/login",
                                    "/login/en", "/b", "/A", "//",  "/a//b", "/%2F",  "/a/b;c", "/a.b/c"};
constexpr std::string_view kUrlSuffixes[]{"", "?q=1", "#f", "?a=/b#c"};

struct UrlSpec {
  uint8_t scheme;
  uint8_t host;
  uint8_t path;
  uint8_t suffix;
  bool port;
};

std::string UrlText(const UrlSpec& spec) {
  return std::string(kSchemes[spec.scheme]) + "://" + Hosts()[spec.host].inUrl + (spec.port ? ":8080" : "") +
         std::string(kPaths[spec.path]) + std::string(kUrlSuffixes[spec.suffix]);
}

RequestUrl RequestUrlOf(const UrlSpec& spec) {
  const std::string_view path = kPaths[spec.path];
  return {Hosts()[spec.host].host, path.empty() ? std::string("/") : std::string(path),
          LowerCase(kSchemes[spec.scheme]) == "https"};
}

const std::vector<std::string>& CookieNames() {
  static const std::vector<std::string> kNames{
      "a",        "b",       "A",       "",    "__Secure-a", "__SECURE-a", "__secure-", "__Host-a",
      "__HOST-a", "__host-", "__Hostx", " a ", "a b",        "\ta",        "\xc3\xa9",
  };
  return kNames;
}

const std::vector<std::string>& CookieValues() {
  static const std::vector<std::string> kValues{
      "1",
      "2",
      "",
      "__Secure-x",
      "__host-y",
      "v=w",
      "\"q\"",
      " sp ",
      "\xc3\xa9",
      std::string(4095, 'v'),
      std::string(4096, 'v'),
  };
  return kValues;
}

// The names of the attributes, by kind: as written, in other cases, padded, and names that are not theirs.
constexpr std::string_view kAttributeNames[][6]{
    {"Expires", "expires", "EXPIRES", " Expires\t", "Expire", "Expiresx"},
    {"Max-Age", "max-age", "MAX-AGE", "Max-Age ", "MaxAge", "Max-Ages"},
    {"Domain", "domain", "DOMAIN", "\tDomain", "Domains", "Dom"},
    {"Path", "path", "PATH", " Path", "Paths", "Pat"},
    {"Secure", "secure", "SECURE", " Secure ", "Secured", "Secur"},
    {"HttpOnly", "httponly", "HTTPONLY", "HttpOnly\t", "HttpOnlyx", "Http-Only"},
    {"SameSite", "samesite", "SAMESITE", " SameSite", "SameSites", "Same-Site"},
    {"Priority", "Partitioned", "", "=", "x", "Comment"},
};

// Seconds from the current second for the dates of Expires attributes.
constexpr int64_t kDateOffsets[]{
    -3'000'000'000,     -86400,          -1, 0, 1, 2, 3600, kMaxAgeSeconds - 1, kMaxAgeSeconds, kMaxAgeSeconds + 1,
    2 * kMaxAgeSeconds, 250'000'000'000,
};

constexpr std::string_view kRawDates[]{
    "Wed, 21 Oct 2026 07:28:00 GMT",
    "31 Feb 2026 00:00:00",
    "29 Feb 2024 00:00:00",
    "29 Feb 2100 0:0:0",
    "1 jan 69 0:0:0",
    "1 jan 70 0:0:0",
    "1 jan 1600 0:0:0",
    "1 jan 1601 0:0:0",
    "24:00:00 1 jan 2027",
    "1 jan 9999 23:59:59",
    "12:34 5 jan 2027 1:2:3",
    "jan 1 2027 1:2:3:4",
    "1:2:345 1 jan 2027",
    "001 jan 2027 1:2:3",
    "1 january 2027 01:02:03",
    "1 ja 2027 1:2:3",
    "",
    "garbage",
    "1 jan 99999 1:2:3",
    "Thu, 01 Jan 1970 00:00:00 GMT",
    "1 jan 2027 1:2:3 extra 5 6",
    "\xff 1 jan 2027 1:2:3",
    "2027-01-02T03:04:05Z",
};

constexpr std::string_view kMaxAges[]{
    "0", "-1", "-0", "1",  "2",  "60",   "3600", "34559999", "34560000", "34560001", "99999999999999999999999",
    "",  "-",  "+5", "5s", " 7", "0x10", "1e3",  "007",
};

const std::vector<std::string>& DomainValues() {
  static const std::vector<std::string> kDomains{
      "example.com",
      ".example.com",
      "EXAMPLE.COM",
      "www.example.com",
      "..example.com",
      "xample.com",
      "le.com",
      "com",
      ".com",
      "com.",
      "example.com.",
      "co.uk",
      ".co.uk",
      "example.co.uk",
      "uk",
      "localhost",
      ".localhost",
      "app.localhost",
      "127.0.0.1",
      "0.0.1",
      "::1",
      "[::1]",
      "2001:db8::1",
      "intranet",
      "x.intranet",
      "github.io",
      "a.github.io",
      "ne.jp",
      "x.ne.jp",
      "",
      ".",
      "ex\xc3\xa4mple.com",
      "a..com",
      "192.0.2.1",
      "2.1",
      "ex%41mple.com",
      std::string(300, 'd') + ".com",
  };
  return kDomains;
}

const std::vector<std::string>& PathValues() {
  static const std::vector<std::string> kPathValues{
      "/", "/a",  "/a/", "/a/b", "/ab",  "/login", "",
      "a", "a/b", "//",  "/A",   "/%2F", "/a b",   "/" + std::string(1100, 'p'),
  };
  return kPathValues;
}

constexpr std::string_view kSameSites[]{"Strict", "lax", "NONE", "None", "", "bogus", "strictly", "Lax\t"};
constexpr std::string_view kFlagValues[]{"", "1", "false"};
constexpr std::string_view kUnknownValues[]{"", "1", "High"};
constexpr std::string_view kSeparators[]{"; ", ";", " ;\t"};

std::string Pad2(int64_t value) { return (value < 10 ? "0" : "") + std::to_string(value); }

// 'date' (seconds since the epoch) in one of the formats that servers send, or that the algorithm also reads.
std::string FormatDate(int64_t date, uint8_t format) {
  static constexpr std::string_view kDays[]{"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};
  static constexpr std::string_view kFullDays[]{"Thursday", "Friday",  "Saturday", "Sunday",
                                                "Monday",   "Tuesday", "Wednesday"};
  static constexpr std::string_view kMonths[]{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  const int64_t days = (date >= 0 ? date : date - 86399) / 86400;
  const int64_t secondOfDay = date - (days * 86400);
  const CivilDate civil = CivilFromDays(days);
  const auto weekday = static_cast<std::size_t>(((days % 7) + 7) % 7);
  const std::string month(kMonths[civil.month - 1]);
  const std::string time =
      Pad2(secondOfDay / 3600) + ":" + Pad2((secondOfDay / 60) % 60) + ":" + Pad2(secondOfDay % 60);
  switch (format % 5) {
    case 0:
      return std::string(kDays[weekday]) + ", " + Pad2(civil.day) + " " + month + " " + std::to_string(civil.year) +
             " " + time + " GMT";
    case 1:
      return std::string(kFullDays[weekday]) + ", " + Pad2(civil.day) + "-" + month + "-" +
             Pad2(((civil.year % 100) + 100) % 100) + " " + time + " GMT";
    case 2:
      return std::string(kDays[weekday]) + " " + month + " " + (civil.day < 10 ? " " : "") + std::to_string(civil.day) +
             " " + time + " " + std::to_string(civil.year);
    case 3:
      return std::to_string(civil.day) + " " + LowerCase(month) + " " + std::to_string(civil.year) + " " +
             std::to_string(secondOfDay / 3600) + ":" + std::to_string((secondOfDay / 60) % 60) + ":" +
             std::to_string(secondOfDay % 60);
    default:
      return time + " " + std::to_string(civil.year) + " " + month + " " + std::to_string(civil.day);
  }
}

enum AttributeKind : uint8_t { kExpires, kMaxAge, kDomain, kPath, kSecure, kHttpOnly, kSameSite, kUnknown };

struct AttributeSpec {
  uint8_t kind;
  uint8_t nameForm;
  uint8_t value;
  uint8_t form;
  uint8_t separator;
  bool hasValue;
};

struct CookieSpec {
  uint8_t name;
  bool hasEqual;
  uint8_t value;
  std::vector<AttributeSpec> attributes;
};

std::string AttributeValue(const AttributeSpec& spec, SysTimePoint now) {
  const auto pick = [&spec](const auto& values) -> std::string {
    return std::string(values[spec.value % std::size(values)]);
  };
  switch (spec.kind) {
    case kExpires: {
      const std::size_t idx = spec.value % (std::size(kDateOffsets) + std::size(kRawDates));
      if (idx >= std::size(kDateOffsets)) {
        return std::string(kRawDates[idx - std::size(kDateOffsets)]);
      }
      return FormatDate(std::chrono::floor<seconds>(now.time_since_epoch()).count() + kDateOffsets[idx], spec.form);
    }
    case kMaxAge:
      return pick(kMaxAges);
    case kDomain:
      return pick(DomainValues());
    case kPath:
      return pick(PathValues());
    case kSecure:
    case kHttpOnly:
      return pick(kFlagValues);
    case kSameSite:
      return pick(kSameSites);
    default:
      return pick(kUnknownValues);
  }
}

std::string SetCookieString(const CookieSpec& spec, SysTimePoint now) {
  std::string str;
  if (spec.hasEqual) {
    str += CookieNames()[spec.name] + "=";
  }
  str += CookieValues()[spec.value];
  for (const AttributeSpec& attribute : spec.attributes) {
    str += kSeparators[attribute.separator];
    str += kAttributeNames[attribute.kind][attribute.nameForm];
    if (attribute.hasValue) {
      str += "=" + AttributeValue(attribute, now);
    }
  }
  return str;
}

// A Set-Cookie value (or a document.cookie assignment) for a URL.
struct SetOp {
  UrlSpec url;
  std::variant<CookieSpec, std::string> cookie;
  bool fromScript;
};

// The Cookie header (or document.cookie) for a URL.
struct GetOp {
  UrlSpec url;
  bool forScript;
};

struct AdvanceOp {
  int64_t nanoseconds;
};

enum JarOpKind : uint8_t { kRemoveExpired, kClear, kCopy, kMove };

struct JarOp {
  uint8_t kind;
};

using Op = std::variant<SetOp, GetOp, AdvanceOp, JarOp>;

struct Limits {
  uint32_t maxCookies;
  uint32_t maxCookiesPerDomain;
};

constexpr Limits kLimits[]{{3000, 180}, {1, 1}, {3, 1}, {4, 3}, {10, 2}, {20, 10}, {6, 6}};

// ---- The properties

// The jar stores, sends, replaces, deletes and evicts the cookies as the RFC, whatever the sequence of operations.
void StoresAndSendsAsTheRfc(uint8_t limitsIdx, int64_t startNanoseconds, const std::vector<Op>& ops) {
  const Limits limits = kLimits[limitsIdx];
  CookieJar jar(limits.maxCookies, limits.maxCookiesPerDomain);
  ModelJar model(limits.maxCookies, limits.maxCookiesPerDomain);
  SysTimePoint now{std::chrono::duration_cast<SysDuration>(std::chrono::nanoseconds{startNanoseconds})};
  for (std::size_t opIdx = 0; opIdx < ops.size(); ++opIdx) {
    const Op& op = ops[opIdx];
    if (const auto* pSet = std::get_if<SetOp>(&op)) {
      const std::string url = UrlText(pSet->url);
      const std::string str = std::holds_alternative<std::string>(pSet->cookie)
                                  ? std::get<std::string>(pSet->cookie)
                                  : SetCookieString(std::get<CookieSpec>(pSet->cookie), now);
      const bool stored = pSet->fromScript ? jar.setDocumentCookie(url, str, now) : jar.setCookie(url, str, now);
      const bool expected = model.store(RequestUrlOf(pSet->url), str, now, pSet->fromScript);
      if (stored != expected) {
        ADD_FAILURE() << "op " << opIdx << (pSet->fromScript ? " script" : "") << " set '" << str << "' from " << url
                      << ": stored " << stored << ", expected " << expected;
        return;
      }
    } else if (const auto* pGet = std::get_if<GetOp>(&op)) {
      const std::string url = UrlText(pGet->url);
      const std::string cookies = pGet->forScript ? jar.documentCookie(url, now) : jar.cookieHeader(url, now);
      const std::string expected = model.retrieve(RequestUrlOf(pGet->url), now, pGet->forScript);
      if (cookies != expected) {
        ADD_FAILURE() << "op " << opIdx << (pGet->forScript ? " script" : "") << " get " << url << ": '" << cookies
                      << "', expected '" << expected << "'";
        return;
      }
    } else if (const auto* pAdvance = std::get_if<AdvanceOp>(&op)) {
      now += std::chrono::duration_cast<SysDuration>(std::chrono::nanoseconds{pAdvance->nanoseconds});
    } else {
      switch (std::get<JarOp>(op).kind) {
        case kRemoveExpired:
          jar.removeExpired(now);
          EXPECT_EQ(jar.size(), model.cookies(now).size());
          break;
        case kClear:
          jar.clear();
          model.clear();
          EXPECT_TRUE(jar.empty());
          break;
        case kCopy: {
          CookieJar copy(jar);
          jar.clear();
          jar = std::move(copy);
          EXPECT_TRUE(copy.empty());  // NOLINT(bugprone-use-after-move,hicpp-invalid-access-moved)
          break;
        }
        default: {
          CookieJar moved(std::move(jar));
          EXPECT_TRUE(jar.empty());  // NOLINT(bugprone-use-after-move,hicpp-invalid-access-moved)
          jar = moved;
          break;
        }
      }
    }
    const std::vector<StoredCookie> cookies = CookiesOf(jar, now);
    const std::vector<StoredCookie> expected = model.cookies(now);
    if (cookies != expected) {
      ADD_FAILURE() << "after op " << opIdx << ", stored:\n"
                    << ToString(cookies) << "expected:\n"
                    << ToString(expected);
      return;
    }
  }
}

// The indexes of a table of 'size' elements.
auto IndexIn(std::size_t size) { return fuzztest::InRange<uint8_t>(0, static_cast<uint8_t>(size - 1)); }

auto UrlSpecDomain() {
  return fuzztest::StructOf<UrlSpec>(IndexIn(std::size(kSchemes)), IndexIn(Hosts().size()), IndexIn(std::size(kPaths)),
                                     IndexIn(std::size(kUrlSuffixes)), fuzztest::Arbitrary<bool>());
}

auto CookieSpecDomain() {
  return fuzztest::StructOf<CookieSpec>(
      IndexIn(CookieNames().size()), fuzztest::Arbitrary<bool>(), IndexIn(CookieValues().size()),
      fuzztest::VectorOf(
          fuzztest::StructOf<AttributeSpec>(IndexIn(std::size(kAttributeNames)), fuzztest::InRange<uint8_t>(0, 5),
                                            fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(),
                                            IndexIn(std::size(kSeparators)), fuzztest::Arbitrary<bool>()))
          .WithMaxSize(8));
}

auto RawSetCookieDomain() {
  return fuzztest::String().WithMaxSize(256).WithDictionary(std::vector<std::string>{
      "; ",        "=",    "Secure",      "HttpOnly", "Domain=",          "Path=/",    "Expires=", "Max-Age=",
      "SameSite=", "None", "Lax",         "Strict",   "__Host-",          "__Secure-", "\t",       "\r",
      "\x7f",      " ",    "example.com", ".",        "1 jan 2027 1:2:3", "0",         "-1"});
}

auto OpDomain() {
  return fuzztest::VariantOf<Op>(
      fuzztest::StructOf<SetOp>(
          UrlSpecDomain(),
          fuzztest::VariantOf<std::variant<CookieSpec, std::string>>(CookieSpecDomain(), RawSetCookieDomain()),
          fuzztest::Arbitrary<bool>()),
      fuzztest::StructOf<GetOp>(UrlSpecDomain(), fuzztest::Arbitrary<bool>()),
      fuzztest::StructOf<AdvanceOp>(fuzztest::OneOf(
          fuzztest::ElementOf<int64_t>({0, 1, 500'000'000, 1'000'000'000, 60'000'000'000, 86'400'000'000'000,
                                        (kMaxAgeSeconds - 1) * 1'000'000'000, kMaxAgeSeconds * 1'000'000'000,
                                        (kMaxAgeSeconds + 1) * 1'000'000'000}),
          fuzztest::InRange<int64_t>(0, 1'000'000'000'000))),
      fuzztest::StructOf<JarOp>(fuzztest::InRange<uint8_t>(0, kMove)));
}

// A start in a second (1.8e9 s), half-way.
constexpr int64_t kSeedStart = 1'800'000'000'500'000'000;

UrlSpec Url(uint8_t host, bool https, uint8_t path = 1) {
  return {static_cast<uint8_t>(https ? 1 : 0), host, path, 0, false};
}

Op Set(UrlSpec url, std::string cookie, bool fromScript = false) { return SetOp{url, std::move(cookie), fromScript}; }

Op Get(UrlSpec url, bool forScript = false) { return GetOp{url, forScript}; }

Op Advance(int64_t secondsCount) { return AdvanceOp{secondsCount * 1'000'000'000}; }

FUZZ_TEST(CookieJarFuzz, StoresAndSendsAsTheRfc)
    .WithDomains(IndexIn(std::size(kLimits)), fuzztest::InRange<int64_t>(0, 3'000'000'000'000'000'000),
                 fuzztest::VectorOf(OpDomain()).WithMaxSize(40))
    .WithSeeds([] {
      // Host indexes in Hosts().
      constexpr uint8_t kExample = 0;
      constexpr uint8_t kWww = 1;
      const std::string atLimit =
          FormatDate(std::chrono::floor<seconds>(std::chrono::nanoseconds{kSeedStart}).count() + kMaxAgeSeconds, 0);
      return std::vector<std::tuple<uint8_t, int64_t, std::vector<Op>>>{
          // SameSite=None requires Secure.
          {0,
           kSeedStart,
           {Set(Url(kExample, true), "a=1; SameSite=None"), Set(Url(kExample, true), "b=1; SameSite=None; Secure"),
            Get(Url(kExample, true))}},
          // The last Domain attribute, even empty, wins.
          {0, kSeedStart, {Set(Url(kWww, false), "a=1; Domain=example.com; Domain="), Get(Url(kExample, false))}},
          // An expired Secure cookie does not prevent an http URL from setting a cookie of its name.
          {0,
           kSeedStart,
           {Set(Url(kExample, true), "a=1; Secure; Max-Age=1"), Advance(2), Set(Url(kExample, false), "a=2"),
            Get(Url(kExample, false))}},
          // Nor does an expired HttpOnly cookie prevent a script from setting it.
          {0,
           kSeedStart,
           {Set(Url(kExample, false), "a=1; HttpOnly; Max-Age=1"), Advance(2), Set(Url(kExample, false), "a=2", true),
            Get(Url(kExample, false), true)}},
          // A cookie set again after it expired is a new one: after the cookies of the same path.
          {0,
           kSeedStart,
           {Set(Url(kExample, false), "a=1; Max-Age=1"), Set(Url(kExample, false), "b=1"), Advance(2),
            Set(Url(kExample, false), "a=2"), Get(Url(kExample, false))}},
          // The non-secure cookies of a full site are evicted first.
          {4,
           kSeedStart,
           {Set(Url(kExample, true), "s=1; Secure"), Set(Url(kExample, false), "n=1"), Set(Url(kExample, false), "m=1"),
            Get(Url(kExample, true))}},
          // An Expires date at the longest lifetime from the current second is within it.
          {0, kSeedStart, {Set(Url(kExample, false), "a=1; Expires=" + atLimit), Get(Url(kExample, false))}},
          // Replacements, deletions, paths and domains.
          {0,
           kSeedStart,
           {Set(Url(kWww, false, 5), "a=1"), Set(Url(kWww, false, 5), "b=2; Path=/"),
            Set(Url(kWww, false), "c=3; Domain=.Example.com"), Get(Url(kWww, false, 5)),
            Set(Url(kWww, false, 5), "a=; Max-Age=0"), Get(Url(kWww, false, 5)), Get(Url(kExample, false))}},
      };
    }());

// The jar refuses the URLs that the client refuses.
void InvalidUrlsThrow(const std::string& url, uint8_t method) {
  CookieJar jar;
  const SysTimePoint now{};
  const bool valid = HttpRequest::IsValidUrl(url);
  try {
    switch (method % 4) {
      case 0:
        static_cast<void>(jar.setCookie(url, "a=1", now));
        break;
      case 1:
        static_cast<void>(jar.cookieHeader(url, now));
        break;
      case 2:
        static_cast<void>(jar.setDocumentCookie(url, "a=1", now));
        break;
      default:
        static_cast<void>(jar.documentCookie(url, now));
        break;
    }
    EXPECT_TRUE(valid) << url;
  } catch (const std::invalid_argument&) {
    EXPECT_FALSE(valid) << url;
  }
}

FUZZ_TEST(CookieJarFuzz, InvalidUrlsThrow)
    .WithDomains(fuzztest::String().WithMaxSize(128).WithDictionary(std::vector<std::string>{
                     "http://", "https://", "ftp://", "[",    "]",    "::1",      ":",           "@",  "/", "?",    "#",
                     "%",       "%41",      " ",      "\r\n", "\x7f", "\xc3\xa9", "example.com", "80", "0", "65536"}),
                 fuzztest::Arbitrary<uint8_t>())
    .WithSeeds({{"http://example.com/", 0},
                {"http://a b/", 0},
                {"http://h/a b", 1},
                {"http://h\xc3\xa9/", 2},
                {"http://h:0/", 3},
                {"ftp://h/", 0}});

}  // namespace
}  // namespace aeronet
