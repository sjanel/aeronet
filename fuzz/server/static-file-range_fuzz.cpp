#include <fcntl.h>
#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <ios>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/temp-file.hpp"

namespace aeronet {

// Reads the file payload of a response (HttpResponseTest is a friend of HttpResponse, as for the unit tests).
class HttpResponseTest {
 public:
  [[nodiscard]] static const FilePayload* FilePayloadOf(const HttpResponse& response) {
    return response.filePayloadPtr();
  }
};

namespace {

// ---- The served files: created once, with a modification time ending in half a second

// 2020-03-04 05:06:07.5 UTC: Last-Modified gives the second, the ETag the nanoseconds.
constexpr int64_t kModifiedSecond = 1583298367;
constexpr long kModifiedNanos = 500000000;

constexpr std::size_t kFileSizes[]{0, 1, 10, 300, 70000, 140000};  // the last one over inlineFileThresholdBytes

struct ServedFile {
  std::string name;
  std::string content;
  std::string etag;  // of the default handler
};

class ServedFiles {
 public:
  ServedFiles() {
    for (std::size_t fileSize : kFileSizes) {
      ServedFile& file = _files.emplace_back();
      file.name = Format("f{}", fileSize);
      file.content.resize(fileSize);
      for (std::size_t pos = 0; pos < fileSize; ++pos) {
        file.content[pos] = static_cast<char>((pos * 7U) + (pos / 251U));
      }
      const std::string path = (_dir.dirPath() / file.name).string();
      std::ofstream(path, std::ios::binary).write(file.content.data(), static_cast<std::streamsize>(fileSize));
      const timespec times[2]{{kModifiedSecond, kModifiedNanos}, {kModifiedSecond, kModifiedNanos}};
      if (::utimensat(AT_FDCWD, path.c_str(), times, 0) != 0) {
        std::abort();
      }
    }
  }

  [[nodiscard]] const std::filesystem::path& dir() const noexcept { return _dir.dirPath(); }

  [[nodiscard]] std::vector<ServedFile>& files() noexcept { return _files; }

 private:
  test::ScopedTempDir _dir{"aeronet-range-fuzz-"};
  std::vector<ServedFile> _files;
};

// The handler configurations.
enum class Setup : uint8_t { Default, NoRange, NoConditional, SmallLimits, NoValidators, kCount };

StaticFileConfig ConfigOf(Setup setup) {
  StaticFileConfig config;
  switch (setup) {
    case Setup::NoRange:
      config.enableRange = false;
      break;
    case Setup::NoConditional:
      config.enableConditional = false;
      break;
    case Setup::SmallLimits:
      config.maxMultipartRanges = 2;
      config.maxMultipartBodySize = 400;
      config.inlineFileThresholdBytes = 0;
      config.headerCacheCapacity = 0;
      break;
    case Setup::NoValidators:
      config.addEtag = false;
      config.addLastModified = false;
      break;
    default:
      break;
  }
  return config;
}

struct Served {
  ServedFiles files;
  std::vector<StaticFileHandler> handlers;
  ConcatenatedHeaders globalHeaders;
  CompressionConfig compressionConfig;
  CompressionState compressionState;
};

Served& GetServed() {
  static Served served;
  static const bool kInitialized = [] {
    for (uint8_t setup = 0; setup < static_cast<uint8_t>(Setup::kCount); ++setup) {
      served.handlers.emplace_back(served.files.dir(), ConfigOf(static_cast<Setup>(setup)));
    }
    served.compressionState.pCompressionConfig = &served.compressionConfig;
    // The entity tag of each file, from the handler.
    for (ServedFile& file : served.files.files()) {
      RawChars inBuffer(Format("GET /{} HTTP/1.1\r\nHost: h\r\n\r\n", file.name));
      HttpRequestView request = test::HttpRequestViewTestAccess::Make();
      if (test::HttpRequestViewTestAccess::ParseHead(request, inBuffer, served.globalHeaders,
                                                     served.compressionState) != http::StatusCodeOK) {
        std::abort();
      }
      file.etag = served.handlers.front()(request).headerValueOrEmpty(http::ETag);
      if (!file.etag.starts_with('"') || !file.etag.contains('-')) {
        std::abort();
      }
    }
    return true;
  }();
  static_cast<void>(kInitialized);
  return served;
}

// ---- HTTP-dates, written independently of the library

struct Civil {
  int64_t year;
  unsigned month;
  unsigned day;
};

// The date of a day count since 1970-01-01 (algorithm of H. Hinnant, "chrono-Compatible Low-Level Date Algorithms").
Civil CivilFromDays(int64_t days) {
  days += 719468;
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const auto doe = static_cast<unsigned>(days - (era * 146097));
  const unsigned yoe = (doe - (doe / 1460U) + (doe / 36524U) - (doe / 146096U)) / 365U;
  const unsigned doy = doe - ((365U * yoe) + (yoe / 4U) - (yoe / 100U));
  const unsigned mp = ((5U * doy) + 2U) / 153U;
  const unsigned day = doy - (((153U * mp) + 2U) / 5U) + 1U;
  const unsigned month = mp < 10U ? mp + 3U : mp - 9U;
  return {static_cast<int64_t>(yoe) + (era * 400) + static_cast<int64_t>(month <= 2U), month, day};
}

constexpr std::string_view kWeekdays[]{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
constexpr std::string_view kMonths[]{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// The HTTP-date of 'seconds' since the epoch (RFC 9110 §5.6.7): 0 IMF-fixdate, 1 rfc850-date, 2 asctime-date.
std::string HttpDate(int64_t seconds, uint8_t format) {
  const int64_t days = seconds / 86400;
  const int64_t secondOfDay = seconds % 86400;
  const Civil civil = CivilFromDays(days);
  const std::string_view weekday = kWeekdays[static_cast<std::size_t>((days + 4) % 7)];
  const std::string_view month = kMonths[civil.month - 1U];
  const auto hour = static_cast<int>(secondOfDay / 3600);
  const auto minute = static_cast<int>((secondOfDay / 60) % 60);
  const auto second = static_cast<int>(secondOfDay % 60);
  switch (format % 3U) {
    case 1:
      return Format("{}, {:02}-{}-{:02} {:02}:{:02}:{:02} GMT", weekday, civil.day, month, civil.year % 100, hour,
                    minute, second);
    case 2:
      return Format("{} {} {:2} {:02}:{:02}:{:02} {}", weekday.substr(0, 3), month, civil.day, hour, minute, second,
                    civil.year);
    default:
      return Format("{}, {:02} {} {} {:02}:{:02}:{:02} GMT", weekday.substr(0, 3), civil.day, month, civil.year, hour,
                    minute, second);
  }
}

// ---- The request: header lines built from their parts, or raw

// A date relative to the Last-Modified second of the file.
struct DateValue {
  uint8_t format;
  int32_t offsetSeconds;
};

// A byte-range-spec, or an element of the list that is not one.
struct RangeSpec {
  uint8_t kind;  // 0: first-last, 1: first-, 2: -suffix, 3: empty element, other: 'raw'
  uint64_t first;
  uint64_t last;
  uint8_t spaces;  // bit 0: OWS before the element, bit 1: after it
  std::string raw;
};

struct RangeLine {
  uint8_t unit;  // 0: "bytes=", 1: "BYTES=", 2: "bytes= " (OWS after '='), other: "items="
  std::vector<RangeSpec> specs;
};

// A member of an If-Match or If-None-Match list.
struct EtagMember {
  uint8_t kind;  // 0: "*", 1: the entity tag of the file, 2: W/ and it, 3: another tag, other: W/ and another tag
  std::string opaque;
};

struct EtagListLine {
  bool noneMatch;
  std::vector<EtagMember> members;
};

struct IfRangeLine {
  uint8_t kind;  // 0: the entity tag of the file, 1: W/ and it, 2: another tag, other: a date
  DateValue date;
};

struct DateLine {
  bool unmodifiedSince;
  DateValue date;
};

// A raw field value of one of the headers, whose effect the model does not predict.
struct RawLine {
  uint8_t header;
  std::string value;
};

using HeaderLine = std::variant<RangeLine, EtagListLine, IfRangeLine, DateLine, RawLine>;

enum class Header : uint8_t { Range, IfMatch, IfNoneMatch, IfRange, IfModifiedSince, IfUnmodifiedSince, kCount };

constexpr std::string_view kHeaderNames[]{"Range",    "If-Match",          "If-None-Match",
                                          "If-Range", "If-Modified-Since", "If-Unmodified-Since"};

Header HeaderOf(const HeaderLine& line) {
  struct Visitor {
    Header operator()(const RangeLine&) const { return Header::Range; }
    Header operator()(const EtagListLine& etagList) const {
      return etagList.noneMatch ? Header::IfNoneMatch : Header::IfMatch;
    }
    Header operator()(const IfRangeLine&) const { return Header::IfRange; }
    Header operator()(const DateLine& date) const {
      return date.unmodifiedSince ? Header::IfUnmodifiedSince : Header::IfModifiedSince;
    }
    Header operator()(const RawLine& raw) const {
      return static_cast<Header>(raw.header % static_cast<uint8_t>(Header::kCount));
    }
  };
  return std::visit(Visitor{}, line);
}

// A field value has no line break or control character but HTAB, and no leading or trailing whitespace.
std::string SanitizedFieldValue(std::string_view value) {
  std::string ret;
  for (char ch : value) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte >= 0x20U ? byte != 0x7FU : ch == '\t') {
      ret.push_back(ch);
    }
  }
  const std::size_t first = ret.find_first_not_of(" \t");
  if (first == std::string::npos) {
    return {};
  }
  return ret.substr(first, ret.find_last_not_of(" \t") + 1U - first);
}

// An opaque-tag of another entity tag: etagc characters (RFC 9110 §8.8.3) but ',', never the tag of a file (no '-').
std::string OtherTag(std::string_view opaque) {
  std::string tag(1, '"');
  for (char ch : opaque) {
    const auto byte = static_cast<unsigned char>(ch);
    if ((byte >= 0x23U && byte <= 0x7EU && ch != ',' && ch != '-') || byte == 0x21U || byte >= 0x80U) {
      tag.push_back(ch);
    }
  }
  return tag.append(1, '"');
}

// The value of a header line, and whether the model predicts its effect.
struct FieldValue {
  std::string value;
  bool predicted{true};
};

FieldValue ValueOf(const HeaderLine& line, const ServedFile& file) {
  struct Visitor {
    FieldValue operator()(const RangeLine& range) const {
      static constexpr std::string_view kUnits[]{"bytes=", "BYTES=", "bytes= ", "items="};
      FieldValue ret{std::string(kUnits[std::min<uint8_t>(range.unit, 3)])};
      for (std::size_t specPos = 0; specPos < range.specs.size(); ++specPos) {
        const RangeSpec& spec = range.specs[specPos];
        if (specPos != 0) {
          ret.value.push_back(',');
        }
        if ((spec.spaces & 1U) != 0) {
          ret.value.push_back(' ');
        }
        switch (spec.kind) {
          case 0:
            ret.value.append(Format("{}-{}", spec.first, spec.last));
            break;
          case 1:
            ret.value.append(Format("{}-", spec.first));
            break;
          case 2:
            ret.value.append(Format("-{}", spec.last));
            break;
          case 3:
            break;
          default:
            ret.value.append(SanitizedFieldValue(spec.raw));
            ret.predicted = false;
            break;
        }
        if ((spec.spaces & 2U) != 0) {
          ret.value.push_back('\t');
        }
      }
      ret.value = SanitizedFieldValue(ret.value);
      return ret;
    }
    FieldValue operator()(const EtagListLine& etagList) const {
      FieldValue ret;
      for (const EtagMember& member : etagList.members) {
        if (!ret.value.empty()) {
          ret.value.append(", ");
        }
        switch (member.kind) {
          case 0:
            ret.value.push_back('*');
            break;
          case 1:
            ret.value.append(pFile->etag);
            break;
          case 2:
            ret.value.append("W/").append(pFile->etag);
            break;
          case 3:
            ret.value.append(OtherTag(member.opaque));
            break;
          default:
            ret.value.append("W/").append(OtherTag(member.opaque));
            break;
        }
      }
      return ret;
    }
    FieldValue operator()(const IfRangeLine& ifRange) const {
      switch (ifRange.kind) {
        case 0:
          return {pFile->etag};
        case 1:
          return {std::string("W/").append(pFile->etag)};
        case 2:
          return {OtherTag("x")};
        default:
          return {HttpDate(kModifiedSecond + ifRange.date.offsetSeconds, ifRange.date.format)};
      }
    }
    FieldValue operator()(const DateLine& date) const {
      return {HttpDate(kModifiedSecond + date.date.offsetSeconds, date.date.format)};
    }
    FieldValue operator()(const RawLine& raw) const { return {SanitizedFieldValue(raw.value), false}; }

    const ServedFile* pFile;
  };
  return std::visit(Visitor{&file}, line);
}

// ---- The model: RFC 9110 §13.2.2 (preconditions) and §14 (ranges), with the limits of the handler

struct ByteRange {
  bool operator==(const ByteRange&) const = default;

  std::size_t offset;
  std::size_t length;
};

struct Expected {
  http::StatusCode status;
  std::vector<ByteRange> ranges;  // of a 206
};

constexpr uint64_t kHuge = std::numeric_limits<uint64_t>::max();

// The value of 1*DIGIT, kHuge beyond 64 bits; false when 'digits' is not 1*DIGIT.
bool ParseDigits(std::string_view digits, uint64_t& value) {
  if (digits.empty()) {
    return false;
  }
  value = 0;
  for (char ch : digits) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const auto digit = static_cast<uint64_t>(ch - '0');
    value = value > (kHuge - digit) / 10U ? kHuge : (value * 10U) + digit;
  }
  return true;
}

// The range of a Range header (RFC 9110 §14.1, §14.2): 206 with the ranges, coalesced when they overlap or touch (in
// the order of the first of their specs), 200 when ignored, 416 when invalid, unsatisfiable or over the limits.
Expected EvaluateRange(std::string_view value, std::size_t fileSize, uint8_t maxRanges,
                       std::size_t maxMultipartBodySize) {
  static constexpr std::string_view kWhitespace = " \t";
  const Expected ignored{http::StatusCodeOK, {}};
  const Expected rejected{http::StatusCodeRangeNotSatisfiable, {}};
  if (value.size() < 6 || !std::ranges::equal(value.substr(0, 6), std::string_view("bytes="), [](char lhs, char rhs) {
        return (lhs >= 'A' && lhs <= 'Z' ? static_cast<char>(lhs - 'A' + 'a') : lhs) == rhs;
      })) {
    return ignored;  // another unit, or no unit
  }
  value.remove_prefix(6);
  if (value.find_first_not_of(kWhitespace) == std::string_view::npos) {
    return rejected;  // no range-spec
  }

  struct Selected {
    ByteRange range;
    std::size_t order;
  };
  std::vector<Selected> selected;
  std::size_t nbSpecs = 0;
  std::size_t nbEmpty = 0;
  bool emptyRepresentation = false;
  for (;;) {
    const std::size_t comma = value.find(',');
    std::string_view spec = value.substr(0, comma);
    const std::size_t first = spec.find_first_not_of(kWhitespace);
    spec = first == std::string_view::npos ? std::string_view{}
                                           : spec.substr(first, spec.find_last_not_of(kWhitespace) + 1U - first);
    if (spec.empty()) {
      if (++nbEmpty > 16U) {
        return rejected;  // the handler ignores at most 16 empty elements
      }
    } else {
      if (++nbSpecs > maxRanges) {
        return rejected;
      }
      const std::size_t dash = spec.find('-');
      if (dash == std::string_view::npos) {
        return rejected;
      }
      uint64_t firstPos = 0;
      uint64_t lastPos = 0;
      const bool hasLast = dash + 1U < spec.size();
      if (dash == 0) {
        // suffix-range
        if (!ParseDigits(spec.substr(1), lastPos)) {
          return rejected;
        }
        if (lastPos != 0 && fileSize == 0) {
          emptyRepresentation = true;
        } else if (lastPos != 0) {
          const std::size_t length = std::min<uint64_t>(lastPos, fileSize);
          selected.push_back({{fileSize - length, length}, nbSpecs});
        }
      } else {
        if (!ParseDigits(spec.substr(0, dash), firstPos) || (hasLast && !ParseDigits(spec.substr(dash + 1), lastPos))) {
          return rejected;
        }
        if (hasLast && lastPos < firstPos) {
          return rejected;
        }
        if (firstPos < fileSize) {
          const uint64_t end = hasLast ? std::min<uint64_t>(lastPos, fileSize - 1U) : fileSize - 1U;
          selected.push_back(
              {{static_cast<std::size_t>(firstPos), static_cast<std::size_t>(end - firstPos + 1U)}, nbSpecs});
        }
      }
    }
    if (comma == std::string_view::npos) {
      break;
    }
    value.remove_prefix(comma + 1U);
  }
  if (nbSpecs == 0) {
    return ignored;
  }
  if (selected.empty()) {
    return emptyRepresentation ? ignored : rejected;
  }

  // Coalesce the ranges that overlap or touch.
  std::ranges::sort(selected, {}, [](const Selected& sel) { return sel.range.offset; });
  std::vector<Selected> coalesced;
  for (const Selected& sel : selected) {
    if (!coalesced.empty() && sel.range.offset <= coalesced.back().range.offset + coalesced.back().range.length) {
      Selected& last = coalesced.back();
      const std::size_t end = std::max(last.range.offset + last.range.length, sel.range.offset + sel.range.length);
      last.range.length = end - last.range.offset;
      last.order = std::min(last.order, sel.order);
    } else {
      coalesced.push_back(sel);
    }
  }
  std::ranges::sort(coalesced, {}, &Selected::order);

  Expected ret{http::StatusCodePartialContent, {}};
  for (const Selected& sel : coalesced) {
    ret.ranges.push_back(sel.range);
  }
  if (ret.ranges.size() > 1U) {
    // The multipart body of the handler: an estimate of its size above maxMultipartBodySize gives a 200.
    static constexpr std::size_t kPerPartOverhead = 4U + 24U + 16U + 24U + 17U + 80U + 4U;  // octet-stream type
    std::size_t estimate = 4U + 24U + 4U;
    for (const ByteRange& range : ret.ranges) {
      estimate += kPerPartOverhead + range.length;
      if (estimate > maxMultipartBodySize) {
        return ignored;
      }
    }
  }
  return ret;
}

// The first line of each header of the request, nullptr when absent.
using RequestLines = std::array<const HeaderLine*, static_cast<std::size_t>(Header::kCount)>;

// Whether an If-Match (strong comparison) or If-None-Match (weak comparison) list designates the file: other tags are
// never its tag.
bool MatchesFile(const EtagListLine& etagList, bool weak) {
  return std::ranges::any_of(etagList.members, [weak](const EtagMember& member) {
    return member.kind == 0 || member.kind == 1 || (weak && member.kind == 2);
  });
}

// The response to a request of predicted header lines (RFC 9110 §13.2.2): If-Match, or If-Unmodified-Since without
// it, then If-None-Match, or If-Modified-Since without it, then If-Range and Range for a GET.
Expected Evaluate(const RequestLines& lines, std::string_view rangeValue, std::size_t fileSize,
                  const StaticFileConfig& config, bool head) {
  const auto line = [&lines](Header header) { return lines[static_cast<std::size_t>(header)]; };
  if (config.enableConditional) {
    if (const HeaderLine* ifMatch = line(Header::IfMatch); ifMatch != nullptr) {
      if (!MatchesFile(std::get<EtagListLine>(*ifMatch), false)) {
        return {http::StatusCodePreconditionFailed, {}};
      }
    } else if (const HeaderLine* ifUnmodified = line(Header::IfUnmodifiedSince);
               ifUnmodified != nullptr && std::get<DateLine>(*ifUnmodified).date.offsetSeconds < 0) {
      return {http::StatusCodePreconditionFailed, {}};
    }
    if (const HeaderLine* ifNoneMatch = line(Header::IfNoneMatch); ifNoneMatch != nullptr) {
      if (MatchesFile(std::get<EtagListLine>(*ifNoneMatch), true)) {
        return {http::StatusCodeNotModified, {}};
      }
    } else if (const HeaderLine* ifModified = line(Header::IfModifiedSince);
               ifModified != nullptr && std::get<DateLine>(*ifModified).date.offsetSeconds >= 0) {
      return {http::StatusCodeNotModified, {}};
    }
  }
  if (!head && config.enableRange && line(Header::Range) != nullptr) {
    // If-Range: the strong entity tag of the file, or its Last-Modified date exactly (RFC 9110 §13.1.5).
    const HeaderLine* ifRange = line(Header::IfRange);
    const bool rangeApplies =
        ifRange == nullptr || std::get<IfRangeLine>(*ifRange).kind == 0 ||
        (std::get<IfRangeLine>(*ifRange).kind > 2 && std::get<IfRangeLine>(*ifRange).date.offsetSeconds == 0);
    if (rangeApplies) {
      return EvaluateRange(rangeValue, fileSize, config.maxMultipartRanges, config.maxMultipartBodySize);
    }
  }
  return {http::StatusCodeOK, {}};
}

// ---- The checks of a response

// The range of a Content-Range "bytes first-last/size", false if it is not one.
bool ParseContentRange(std::string_view value, std::size_t fileSize, ByteRange& range) {
  if (!value.starts_with("bytes ")) {
    return false;
  }
  value.remove_prefix(6);
  const std::size_t dash = value.find('-');
  const std::size_t slash = value.find('/');
  uint64_t first = 0;
  uint64_t last = 0;
  uint64_t size = 0;
  if (dash == std::string_view::npos || slash == std::string_view::npos || slash < dash ||
      !ParseDigits(value.substr(0, dash), first) || !ParseDigits(value.substr(dash + 1, slash - dash - 1), last) ||
      !ParseDigits(value.substr(slash + 1), size) || size != fileSize || last < first || last >= fileSize) {
    return false;
  }
  range = {static_cast<std::size_t>(first), static_cast<std::size_t>(last - first + 1U)};
  return true;
}

// The ranges of a multipart/byteranges body (RFC 9110 §14.6), each holding the bytes of the file it names.
std::vector<ByteRange> ParseByteranges(std::string_view contentType, std::string_view body, const ServedFile& file) {
  static constexpr std::string_view kPrefix = "multipart/byteranges; boundary=";
  std::vector<ByteRange> ranges;
  if (!contentType.starts_with(kPrefix)) {
    ADD_FAILURE() << "Content-Type of a multipart 206: " << contentType;
    return ranges;
  }
  const std::string delimiter = std::string("\r\n--").append(contentType.substr(kPrefix.size()));
  for (;;) {
    if (!body.starts_with(delimiter)) {
      ADD_FAILURE() << "no delimiter before " << body.substr(0, 64);
      return ranges;
    }
    body.remove_prefix(delimiter.size());
    if (body == "--\r\n") {
      return ranges;
    }
    static constexpr std::string_view kTypeLine = "\r\nContent-Type: application/octet-stream\r\nContent-Range: ";
    const std::size_t headersEnd = body.find("\r\n\r\n", kTypeLine.size());
    ByteRange range{};
    if (!body.starts_with(kTypeLine) || headersEnd == std::string_view::npos ||
        !ParseContentRange(body.substr(kTypeLine.size(), headersEnd - kTypeLine.size()), file.content.size(), range)) {
      ADD_FAILURE() << "part headers: " << body.substr(0, 128);
      return ranges;
    }
    body.remove_prefix(headersEnd + 4U);
    if (body.size() < range.length) {
      ADD_FAILURE() << "part shorter than its range";
      return ranges;
    }
    EXPECT_TRUE(body.substr(0, range.length) == std::string_view(file.content).substr(range.offset, range.length))
        << "bytes of the part " << range.offset << '+' << range.length;
    body.remove_prefix(range.length);
    ranges.push_back(range);
  }
}

// The body of a 200 or of a single range 206: in memory, or the file sent from its descriptor.
void ExpectBody(const HttpResponse& response, std::string_view expected, std::size_t offset) {
  if (const FilePayload* pFile = HttpResponseTest::FilePayloadOf(response); pFile != nullptr) {
    EXPECT_EQ(pFile->offset, offset);
    EXPECT_EQ(pFile->length, expected.size());
  } else {
    EXPECT_TRUE(response.bodyInMemory() == expected) << "body of " << response.bodyInMemory().size() << " bytes";
  }
}

// A response is one that the request allows, consistent with the file, and the one of the model when 'pExpected'.
void CheckResponse(const HttpResponse& response, const ServedFile& file, const StaticFileConfig& config, bool head,
                   const Expected* pExpected) {
  const http::StatusCode status = response.status();
  if (pExpected != nullptr) {
    ASSERT_EQ(status, pExpected->status);
  }
  EXPECT_EQ(response.headerValueOrEmpty(http::AcceptRanges), config.enableRange ? "bytes" : "none");
  EXPECT_EQ(response.headerValueOrEmpty(http::ETag), config.addEtag ? std::string_view(file.etag) : "");
  EXPECT_EQ(response.headerValueOrEmpty(http::LastModified),
            config.addLastModified ? HttpDate(kModifiedSecond, 0) : std::string());
  const std::string_view content = file.content;
  switch (status) {
    case http::StatusCodeOK:
      EXPECT_TRUE(response.headerValueOrEmpty(http::ContentRange).empty());
      if (!head) {  // the response to a HEAD keeps no body
        ExpectBody(response, content, 0);
      }
      break;
    case http::StatusCodePartialContent: {
      ASSERT_FALSE(head || !config.enableRange) << "206 to a HEAD, or with ranges disabled";
      std::vector<ByteRange> ranges;
      if (const std::string_view contentRange = response.headerValueOrEmpty(http::ContentRange);
          !contentRange.empty()) {
        ByteRange range{};
        ASSERT_TRUE(ParseContentRange(contentRange, content.size(), range)) << contentRange;
        ExpectBody(response, content.substr(range.offset, range.length), range.offset);
        ranges.push_back(range);
      } else {
        ranges = ParseByteranges(response.headerValueOrEmpty(http::ContentType), response.bodyInMemory(), file);
        EXPECT_GE(ranges.size(), 2U);
        EXPECT_LE(ranges.size(), config.maxMultipartRanges);
        EXPECT_LE(response.bodyInMemory().size(), config.maxMultipartBodySize);
        std::vector<ByteRange> sorted = ranges;
        std::ranges::sort(sorted, {}, &ByteRange::offset);
        for (std::size_t rangePos = 1; rangePos < sorted.size(); ++rangePos) {
          EXPECT_GT(sorted[rangePos].offset, sorted[rangePos - 1].offset + sorted[rangePos - 1].length)
              << "ranges overlapping or touching";
        }
      }
      if (pExpected != nullptr) {
        EXPECT_EQ(ranges, pExpected->ranges);
      }
      break;
    }
    case http::StatusCodeRangeNotSatisfiable:
      EXPECT_FALSE(head || !config.enableRange);
      EXPECT_EQ(response.headerValueOrEmpty(http::ContentRange), Format("bytes */{}", content.size()));
      break;
    case http::StatusCodeNotModified:
      EXPECT_TRUE(config.enableConditional);
      EXPECT_EQ(response.bodySize(), 0U);
      break;
    case http::StatusCodePreconditionFailed:
      EXPECT_TRUE(config.enableConditional);
      break;
    default:
      ADD_FAILURE() << "status " << status;
      break;
  }
}

// ---- Fuzz test

// The handler answers a GET or a HEAD of a file with the status, the ranges and the bytes that RFC 9110 gives for its
// preconditions and its Range, within the limits of its configuration.
void ServesTheRangesAndPreconditionsOfTheRfc(uint8_t fileIndex, uint8_t setupIndex, bool head,
                                             const std::vector<HeaderLine>& lines) {
  Served& served = GetServed();
  const ServedFile& file = served.files.files()[fileIndex % std::size(kFileSizes)];
  const std::size_t setupPos = setupIndex % static_cast<uint8_t>(Setup::kCount);
  const StaticFileConfig config = ConfigOf(static_cast<Setup>(setupPos));

  RequestLines requestLines{};
  std::string rawRequest = Format("{} /{} HTTP/1.1\r\nHost: h\r\n", head ? "HEAD" : "GET", file.name);
  bool predicted = true;
  std::string rangeValue;
  for (const HeaderLine& line : lines) {
    const auto headerPos = static_cast<std::size_t>(HeaderOf(line));
    if (requestLines[headerPos] != nullptr) {
      continue;  // one line per header
    }
    requestLines[headerPos] = &line;
    FieldValue value = ValueOf(line, file);
    predicted = predicted && value.predicted;
    if (headerPos == static_cast<std::size_t>(Header::Range)) {
      rangeValue = value.value;
    }
    rawRequest.append(kHeaderNames[headerPos]).append(": ").append(value.value).append(http::CRLF);
  }
  rawRequest.append(http::CRLF);

  RawChars inBuffer(rawRequest);
  HttpRequestView request = test::HttpRequestViewTestAccess::Make();
  ASSERT_EQ(
      test::HttpRequestViewTestAccess::ParseHead(request, inBuffer, served.globalHeaders, served.compressionState),
      http::StatusCodeOK)
      << rawRequest;
  const HttpResponse response = served.handlers[setupPos](request);
  if (predicted) {
    const Expected expected = Evaluate(requestLines, rangeValue, file.content.size(), config, head);
    CheckResponse(response, file, config, head, &expected);
  } else {
    CheckResponse(response, file, config, head, nullptr);
  }
}

auto DateValueDomain() {
  return fuzztest::StructOf<DateValue>(
      fuzztest::InRange<uint8_t>(0, 2),
      fuzztest::OneOf(fuzztest::InRange<int32_t>(-3, 3), fuzztest::InRange<int32_t>(-100000, 100000),
                      // rfc850-date years stay within 50 years of now (RFC 9110 §5.6.7)
                      fuzztest::InRange<int32_t>(-300000000, 300000000)));
}

auto PositionDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint64_t>(0, 400), fuzztest::InRange<uint64_t>(69000, 141000),
                         fuzztest::Arbitrary<uint64_t>());
}

std::vector<std::string> RangeDictionary() {
  return {"bytes=",
          "bytes",
          "=",
          "-",
          ",",
          " ",
          "\t",
          "0",
          "1-",
          "-1",
          "18446744073709551615",
          "99999999999999999999",
          "W/",
          "\"",
          "*",
          "GMT",
          "Wed, 04 Mar 2020 05:06:07 GMT"};
}

auto HeaderLineDomain() {
  return fuzztest::VariantOf<HeaderLine>(
      fuzztest::StructOf<RangeLine>(
          fuzztest::InRange<uint8_t>(0, 3),
          fuzztest::VectorOf(fuzztest::StructOf<RangeSpec>(fuzztest::InRange<uint8_t>(0, 4), PositionDomain(),
                                                           PositionDomain(), fuzztest::InRange<uint8_t>(0, 3),
                                                           fuzztest::String().WithDictionary(RangeDictionary())))
              .WithMaxSize(24)),
      fuzztest::StructOf<EtagListLine>(
          fuzztest::Arbitrary<bool>(),
          fuzztest::VectorOf(fuzztest::StructOf<EtagMember>(fuzztest::InRange<uint8_t>(0, 4), fuzztest::String()))
              .WithMaxSize(4)),
      fuzztest::StructOf<IfRangeLine>(fuzztest::InRange<uint8_t>(0, 3), DateValueDomain()),
      fuzztest::StructOf<DateLine>(fuzztest::Arbitrary<bool>(), DateValueDomain()),
      fuzztest::StructOf<RawLine>(fuzztest::Arbitrary<uint8_t>(),
                                  fuzztest::String().WithDictionary(RangeDictionary())));
}

using Lines = std::vector<HeaderLine>;

RangeLine Ranges(std::vector<RangeSpec> specs) { return {0, std::move(specs)}; }
RangeSpec Spec(uint64_t first, uint64_t last) { return {0, first, last, 0, {}}; }
RangeSpec Suffix(uint64_t length) { return {2, 0, length, 0, {}}; }
RangeSpec From(uint64_t first) { return {1, first, 0, 0, {}}; }
RawLine Raw(Header header, std::string value) { return {static_cast<uint8_t>(header), std::move(value)}; }

// Requests of the unit tests (file index 2: 10 bytes, 3: 300 bytes, 5: over the inline threshold).
std::vector<std::tuple<uint8_t, uint8_t, bool, Lines>> Seeds() {
  return {
      {2, 0, false, Lines{Ranges({Spec(2, 5)})}},
      {2, 0, false, Lines{Ranges({Suffix(3)}), Raw(Header::IfMatch, "\"x\", *")}},
      {2, 0, false, Lines{Ranges({From(3), Spec(100, 200)})}},
      {3, 0, false, Lines{Ranges({Spec(0, 1), Spec(4, 5), Spec(3, 3), Suffix(10)})}},
      {3, 3, false, Lines{Ranges({Spec(0, 1), Spec(10, 20), Spec(30, 40)})}},
      {5, 0, false, Lines{Ranges({From(100000), Spec(0, 99)})}},
      {0, 0, false, Lines{Ranges({Suffix(1)})}},
      {0, 0, false, Lines{Ranges({From(0)})}},
      {2, 0, false, Lines{Raw(Header::Range, "bytes=2 -5")}},
      {2, 0, false, Lines{Raw(Header::Range, "items=2-5")}},
      {2, 0, false, Lines{Raw(Header::Range, "bytes=, 2-5,,")}},
      {2, 0, false, Lines{Raw(Header::Range, "bytes=,,,")}},
      {2, 0, false, Lines{IfRangeLine{0, {}}, Ranges({Spec(2, 5)})}},
      {2, 0, false, Lines{IfRangeLine{1, {}}, Ranges({Spec(2, 5)})}},
      {2, 0, false, Lines{IfRangeLine{3, {0, 0}}, Ranges({Spec(2, 5)})}},
      {2, 0, false, Lines{IfRangeLine{3, {2, 1}}, Ranges({Spec(2, 5)})}},
      {2, 0, false, Lines{EtagListLine{false, {{3, "v1"}, {0, ""}}}}},
      {2, 0, false, Lines{EtagListLine{false, {{2, ""}}}}},
      {2, 0, true, Lines{EtagListLine{true, {{2, ""}}}, DateLine{false, {0, -5}}}},
      {2, 0, false, Lines{DateLine{false, {1, 0}}}},
      {2, 0, false, Lines{DateLine{false, {0, -1}}}},
      {2, 0, false, Lines{DateLine{true, {2, -1}}, Ranges({Spec(0, 0)})}},
      {2, 4, false, Lines{DateLine{true, {0, 0}}, EtagListLine{true, {{1, ""}}}}},
      {4, 1, false, Lines{Ranges({Spec(0, 0)}), EtagListLine{true, {{4, "a"}}}}},
      {2, 2, false, Lines{EtagListLine{false, {{4, "a"}}}, Ranges({Spec(1, 1)})}},
  };
}

FUZZ_TEST(StaticFileRangeFuzz, ServesTheRangesAndPreconditionsOfTheRfc)
    .WithDomains(fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<bool>(),
                 fuzztest::VectorOf(HeaderLineDomain()).WithMaxSize(8))
    .WithSeeds(Seeds);

}  // namespace
}  // namespace aeronet
