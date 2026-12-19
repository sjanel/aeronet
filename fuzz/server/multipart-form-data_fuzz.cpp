#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/multipart-form-data.hpp"

namespace aeronet {
namespace {

using namespace std::string_view_literals;

constexpr std::string_view kCRLF = "\r\n";

// The characters of a boundary (bchars, RFC 2046 §5.1.1), and ';', which the library accepts in a quoted one.
constexpr std::string_view kBoundaryChars =
    "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ'()+_,-./:=? ;";

// In the body templates of the fuzz tests, each such byte stands for the boundary.
constexpr char kBoundaryMarker = '\x01';

std::string_view Trim(std::string_view str) {
  static constexpr std::string_view kWhitespace = " \t";
  const std::size_t first = str.find_first_not_of(kWhitespace);
  return first == std::string_view::npos ? std::string_view{}
                                         : str.substr(first, str.find_last_not_of(kWhitespace) + 1U - first);
}

bool EqualIgnoreCase(std::string_view lhs, std::string_view rhs) {
  return std::ranges::equal(lhs, rhs, [](char lch, char rch) {
    const auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; };
    return lower(lch) == lower(rch);
  });
}

// Whether 'str' is a token (RFC 9110 §5.6.2), which a parameter value needs no quotes for.
bool IsToken(std::string_view str) {
  static constexpr std::string_view kTokenSymbols = "!#$%&'*+-.^_`|~";
  return !str.empty() && std::ranges::all_of(str, [](char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           kTokenSymbols.contains(ch);
  });
}

// The body of a template: each kBoundaryMarker replaced by 'boundary'.
std::string BodyOf(std::string_view bodyTemplate, std::string_view boundary) {
  std::string body;
  for (char ch : bodyTemplate) {
    if (ch == kBoundaryMarker) {
      body.append(boundary);
    } else {
      body.push_back(ch);
    }
  }
  return body;
}

// The Content-Type of a form with 'boundary', quoted when it is not a token or when 'quote'.
std::string ContentTypeOf(std::string_view boundary, bool quote) {
  std::string contentType("multipart/form-data; boundary=");
  if (quote || !IsToken(boundary)) {
    contentType.append(1, '"').append(boundary).append(1, '"');
  } else {
    contentType.append(boundary);
  }
  return contentType;
}

// ---- The reference: the framing of RFC 2046 §5.1.1, without the parameters of Content-Disposition

struct ReferenceHeader {
  bool operator==(const ReferenceHeader&) const = default;

  std::string name;
  std::string value;
};

struct ReferencePart {
  std::vector<ReferenceHeader> headers;
  std::string value;
};

struct ReferenceForm {
  std::vector<ReferencePart> parts;
  bool valid{false};
};

// The parts of 'body' as RFC 2046 §5.1.1 frames them, with the restrictions of the library: no preamble, no transport
// padding after a boundary, and only CRLF or CRLF CRLF after the close delimiter. Each part is the bytes between two
// delimiters (CRLF "--" boundary): header lines (RFC 7578 §4.2: a part has at least Content-Disposition), an empty
// line, then the content. A header line is a name, a ':' and a value, both without surrounding spaces and tabs.
ReferenceForm ParseReference(std::string_view boundary, std::string_view body) {
  const std::string dashBoundary = std::string("--").append(boundary);
  const std::string delimiter = std::string(kCRLF).append(dashBoundary);
  if (!body.starts_with(dashBoundary) || !body.substr(dashBoundary.size()).starts_with(kCRLF)) {
    return {};
  }
  ReferenceForm form;
  std::size_t partPos = dashBoundary.size() + kCRLF.size();
  for (;;) {
    const std::size_t delimiterPos = body.find(delimiter, partPos);
    if (delimiterPos == std::string_view::npos) {
      return {};
    }
    std::string_view part = body.substr(partPos, delimiterPos - partPos);
    ReferencePart& refPart = form.parts.emplace_back();
    for (;;) {
      const std::size_t lineEnd = part.find(kCRLF);
      if (lineEnd == std::string_view::npos) {
        return {};  // no empty line after the headers
      }
      const std::string_view line = part.substr(0, lineEnd);
      part.remove_prefix(lineEnd + kCRLF.size());
      if (line.empty()) {
        break;
      }
      const std::size_t colon = line.find(':');
      if (colon == std::string_view::npos || Trim(line.substr(0, colon)).empty()) {
        return {};
      }
      refPart.headers.emplace_back(std::string(Trim(line.substr(0, colon))), std::string(Trim(line.substr(colon + 1))));
    }
    refPart.value = part;

    std::string_view rest = body.substr(delimiterPos + delimiter.size());
    if (rest.starts_with("--")) {
      rest.remove_prefix(2);
      if (rest.empty() || rest == kCRLF || rest == "\r\n\r\n") {
        form.valid = true;
        return form;
      }
      return {};
    }
    if (!rest.starts_with(kCRLF)) {
      return {};
    }
    partPos = delimiterPos + delimiter.size() + kCRLF.size();
  }
}

// ---- What the library parsed

struct PartSnapshot {
  bool operator==(const PartSnapshot&) const = default;

  std::string name;
  std::string filename;
  std::string contentType;
  std::string value;
  std::vector<ReferenceHeader> headers;
  bool hasFilename;
};

std::vector<PartSnapshot> Snapshot(const MultipartFormData& form) {
  std::vector<PartSnapshot> parts;
  for (const MultipartFormData::Part& part : form.parts()) {
    PartSnapshot& snapshot =
        parts.emplace_back(std::string(part.name), std::string(part.filename), std::string(part.contentType),
                           std::string(part.value), std::vector<ReferenceHeader>{}, part.hasFilename());
    for (const MultipartHeaderView& header : part.headers()) {
      snapshot.headers.emplace_back(std::string(header.name), std::string(header.value));
    }
  }
  return parts;
}

bool IsViewOf(std::string_view view, std::string_view body) {
  return view.empty() || (view.data() >= body.data() && view.data() + view.size() <= body.data() + body.size());
}

// The properties of any parsed form: an invalid one has no parts, a valid one at least one, each with a name, its
// content type the value of its first Content-Type header, all views of the body.
void ExpectConsistentForm(const MultipartFormData& form, std::string_view body) {
  if (!form.valid()) {
    EXPECT_TRUE(form.parts().empty()) << "invalid form (" << form.invalidReason() << ") with parts";
    return;
  }
  ASSERT_FALSE(form.parts().empty());
  for (const MultipartFormData::Part& part : form.parts()) {
    EXPECT_FALSE(part.name.empty());
    EXPECT_TRUE(part.hasFilename() || part.filename.empty());
    const auto contentTypeIt = std::ranges::find_if(
        part.headers(), [](const MultipartHeaderView& header) { return EqualIgnoreCase(header.name, "content-type"); });
    EXPECT_EQ(part.contentType, contentTypeIt == part.headers().end() ? std::string_view{} : contentTypeIt->value);
    EXPECT_TRUE(IsViewOf(part.name, body) && IsViewOf(part.filename, body) && IsViewOf(part.contentType, body) &&
                IsViewOf(part.value, body));
    for (const MultipartHeaderView& header : part.headers()) {
      EXPECT_TRUE(IsViewOf(header.name, body) && IsViewOf(header.value, body));
    }
  }
}

// Copies and moves of '*pForm' have its parts, headers included, once it is destroyed.
void ExpectCopiesAndMovesKeepTheParts(std::unique_ptr<MultipartFormData> pForm) {
  const std::vector<PartSnapshot> expected = Snapshot(*pForm);
  MultipartFormData copied(*pForm);
  MultipartFormData copyAssigned;
  copyAssigned = *pForm;
  MultipartFormData moved(std::move(*pForm));
  pForm.reset();
  MultipartFormData moveAssigned;
  moveAssigned = std::move(moved);
  EXPECT_EQ(Snapshot(copied), expected) << "copy";
  EXPECT_EQ(Snapshot(copyAssigned), expected) << "copy assignment";
  EXPECT_EQ(Snapshot(moveAssigned), expected) << "moves";
}

constexpr MultipartFormDataOptions kNoLimits{.maxParts = 0, .maxHeadersPerPart = 0, .maxPartSizeBytes = 0};

// The reasons of a form framed right whose Content-Disposition is wrong.
bool IsContentDispositionReason(std::string_view reason) {
  return reason.contains("Content-Disposition") || reason == "multipart part missing name parameter";
}

// ---- Seeds and dictionary

std::vector<std::string> MultipartDictionary() {
  return {
      "\r\n",
      "\r\n\r\n",
      "--\x01\r\n",
      "\r\n--\x01\r\n",
      "\r\n--\x01--",
      "\r\n--\x01--\r\n",
      "Content-Disposition: form-data; name=\"a\"\r\n",
      "Content-Disposition: form-data; name=b\r\n\r\n",
      "Content-Disposition:",
      "form-data",
      "; name=",
      "; filename=\"f.txt\"",
      "; filename*=utf-8''f.txt",
      "Content-Type: text/plain\r\n",
      "content-type:",
      "X-A: 1\r\n",
      "\"",
      ";",
      ":",
  };
}

// Bodies of the unit tests (kBoundaryMarker for the boundary), and the findings.
std::vector<std::string> BodySeeds() {
  return {
      "--\x01\r\nContent-Disposition: form-data; name=\"field1\"\r\n\r\nvalue-1\r\n--\x01\r\n"
      "Content-Disposition: form-data; name=\"file\"; filename=\"hello.txt\"\r\nContent-Type: text/plain\r\n\r\n"
      "file-content\r\n--\x01--\r\n",
      "--\x01\r\nContent-Disposition: form-data; name=\"up;load\"; filename=\"report; v2.txt\"\r\n\r\npayload\r\n"
      "--\x01--\r\n",
      "--\x01\r\nContent-Disposition: form-data; name=\"upload\"; filename*=utf-8''sample.bin\r\n"
      "Content-Type: application/octet-stream\r\n\r\npayload\r\n--\x01--",
      "--\x01\r\nContent-Disposition: form-data; name=a; value=\"b; something=c\"; "
      "data=\"d\"\r\n\r\n1\r\n--\x01--\r\n\r\n",
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n\r\n--\x01\r\nContent-Disposition: form-data; "
      "name=b\r\n"
      "X-A: 1\r\n\r\n\r\n\r\n--\x01--",
      // malformed bodies
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n--\x01--\r\ntrailing",
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\n\r ",
      "--\x01\r\nX-A: 1\r\n\r\n1\r\n--\x01--",
      "--\x01\r\nContent-Disposition: form-data;\r\n\r\n1\r\n--\x01--",
      "--\x01\r\nContent-Disposition: attachment; name=a\r\n\r\n1\r\n--\x01--",
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n--\x01X\r\n",
      // findings: headers ended by a line break alone, headers searched in a later part (boundary "b:c"), a part
      // starting with an empty line, an invalid part after a valid one
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\nvalue\r\n--\x01--",
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\nX-A: 1\r\n--\x01\r\n"
      "Content-Disposition: form-data; name=\"b\"\r\n\r\nvalue\r\n--\x01--",
      "--\x01\r\n\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nvalue\r\n--\x01--",
      "--\x01\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n--\x01\r\nX-A: 1\r\n\r\n2\r\n--\x01--",
  };
}

std::vector<std::string> BoundarySeeds() { return {"TestBoundary", "Aa--123", "a;b", "b:c", "x", " ?"}; }

auto BoundaryDomain() {
  return fuzztest::StringOf(fuzztest::ElementOf(std::vector<char>(kBoundaryChars.begin(), kBoundaryChars.end())))
      .WithMinSize(1)
      .WithMaxSize(70);
}

// ---- Fuzz tests

// A body is parsed into the parts that the framing of RFC 2046 gives, and accepted if each has a valid
// Content-Disposition. Copies and moves of the form keep its parts.
void FramesLikeTheRfc(const std::string& boundary, bool quote, const std::string& bodyTemplate) {
  const std::string body = BodyOf(bodyTemplate, boundary);
  auto pForm = std::make_unique<MultipartFormData>(ContentTypeOf(boundary, quote), body, kNoLimits);
  ExpectConsistentForm(*pForm, body);
  const ReferenceForm reference = ParseReference(boundary, body);
  if (pForm->valid()) {
    ASSERT_TRUE(reference.valid) << "accepted a body the framing of RFC 2046 rejects";
    const std::vector<PartSnapshot> parts = Snapshot(*pForm);
    ASSERT_EQ(parts.size(), reference.parts.size());
    for (std::size_t partPos = 0; partPos < parts.size(); ++partPos) {
      EXPECT_EQ(parts[partPos].headers, reference.parts[partPos].headers) << "part " << partPos;
      EXPECT_EQ(parts[partPos].value, reference.parts[partPos].value) << "part " << partPos;
    }
  } else if (reference.valid) {
    EXPECT_TRUE(IsContentDispositionReason(pForm->invalidReason()))
        << "rejected a body framed right: " << pForm->invalidReason();
  }
  ExpectCopiesAndMovesKeepTheParts(std::move(pForm));
}

FUZZ_TEST(MultipartFormDataFuzz, FramesLikeTheRfc)
    .WithDomains(BoundaryDomain(), fuzztest::Arbitrary<bool>(),
                 fuzztest::String().WithDictionary(MultipartDictionary()))
    .WithSeeds([] {
      std::vector<std::tuple<std::string, bool, std::string>> seeds;
      for (const std::string& boundary : BoundarySeeds()) {
        for (std::string& body : BodySeeds()) {
          seeds.emplace_back(boundary, boundary.size() % 2U == 0, std::move(body));
        }
      }
      return seeds;
    });

// Limits only reject forms exceeding them: a form is accepted under limits when it is without them and has at most
// 'maxParts' parts, 'maxHeadersPerPart' headers in each, 'maxPartSizeBytes' bytes of content in each (0: no limit).
void LimitsRejectOnlyWhatExceedsThem(const std::string& boundary, const std::string& bodyTemplate, uint8_t maxParts,
                                     uint8_t maxHeadersPerPart, uint16_t maxPartSizeBytes) {
  const std::string body = BodyOf(bodyTemplate, boundary);
  const std::string contentType = ContentTypeOf(boundary, false);
  const MultipartFormData unlimited(contentType, body, kNoLimits);
  const MultipartFormData limited(
      contentType, body,
      {.maxParts = maxParts, .maxHeadersPerPart = maxHeadersPerPart, .maxPartSizeBytes = maxPartSizeBytes});
  ExpectConsistentForm(limited, body);
  const auto parts = unlimited.parts();
  const bool withinLimits = (maxParts == 0 || parts.size() <= maxParts) &&
                            std::ranges::all_of(parts, [&](const MultipartFormData::Part& part) {
                              return (maxHeadersPerPart == 0 || part.headers().size() <= maxHeadersPerPart) &&
                                     (maxPartSizeBytes == 0 || part.value.size() <= maxPartSizeBytes);
                            });
  ASSERT_EQ(limited.valid(), unlimited.valid() && withinLimits) << limited.invalidReason();
  if (limited.valid()) {
    EXPECT_EQ(Snapshot(limited), Snapshot(unlimited));
  }
}

FUZZ_TEST(MultipartFormDataFuzz, LimitsRejectOnlyWhatExceedsThem)
    .WithDomains(BoundaryDomain(), fuzztest::String().WithDictionary(MultipartDictionary()),
                 fuzztest::InRange<uint8_t>(0, 4), fuzztest::InRange<uint8_t>(0, 4), fuzztest::InRange<uint16_t>(0, 16))
    .WithSeeds([] {
      std::vector<std::tuple<std::string, std::string, uint8_t, uint8_t, uint16_t>> seeds;
      for (std::string& body : BodySeeds()) {
        seeds.emplace_back("TestBoundary", body, 1, 1, 4);
        seeds.emplace_back("b:c", std::move(body), 2, 0, 0);
      }
      return seeds;
    });

// A part of a form built by the fuzz test.
struct BuiltPart {
  std::string name;
  std::string filename;  // given in 'filename*' if 'filenameStar' (attr-chars only then), else in 'filename'
  std::string contentType;
  std::vector<std::pair<std::string, std::string>> headers;  // after Content-Disposition and Content-Type
  std::string value;
  uint8_t flags;  // 1: has a filename, 2: filename*, 4: quote the parameters, 8: Content-Type, 16: lower case names
};

// Characters of a quoted string value, as the library returns it (quotes stripped, nothing unescaped).
bool IsQuotedValueChar(char ch) { return ch != '"' && ch != '\\' && ch != '\r' && ch != '\n'; }

// The attr-chars of RFC 8187 §3.2.1, which a filename* value without percent-encoding has.
bool IsAttrChar(char ch) {
  static constexpr std::string_view kSymbols = "!#$&+-.^_`|~";
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || kSymbols.contains(ch);
}

bool IsHeaderValueChar(char ch) { return ch != '\r' && ch != '\n'; }

// Appends a parameter value, quoted when it is not a token or when 'quote'.
void AppendParameterValue(std::string& out, std::string_view value, bool quote) {
  if (quote || !IsToken(value)) {
    out.append(1, '"').append(value).append(1, '"');
  } else {
    out.append(value);
  }
}

// A form built from 'parts' with 'boundary' is parsed back to them, unless a part holds the delimiter.
void BuiltFormsParseBack(const std::string& boundary, bool quoteBoundary, std::vector<BuiltPart> parts,
                         bool trailingCRLF) {
  if (parts.empty()) {
    return;
  }
  const std::string delimiter = std::string("\r\n--").append(boundary);
  std::string body = std::string("--").append(boundary).append(kCRLF);
  std::vector<PartSnapshot> expected;
  for (BuiltPart& part : parts) {
    // The values that the format cannot convey are adjusted.
    const bool filenameStar = (part.flags & 2U) != 0;
    std::erase_if(part.name, [](char ch) { return !IsQuotedValueChar(ch); });
    if (part.name.empty()) {
      part.name = "n";
    }
    std::erase_if(part.filename,
                  [filenameStar](char ch) { return filenameStar ? !IsAttrChar(ch) : !IsQuotedValueChar(ch); });
    const bool hasFilename = (part.flags & 1U) != 0 && (!filenameStar || !part.filename.empty());
    const bool quote = (part.flags & 4U) != 0;
    const bool lowerCase = (part.flags & 16U) != 0;

    PartSnapshot& snapshot = expected.emplace_back();
    std::string partText;
    const auto addHeader = [&](std::string_view name, std::string_view value) {
      partText.append(name).append(": ").append(value).append(kCRLF);
      snapshot.headers.emplace_back(std::string(name), std::string(Trim(value)));
    };

    std::string disposition("form-data; name=");
    AppendParameterValue(disposition, part.name, quote);
    if (hasFilename && filenameStar) {
      disposition.append("; filename*=utf-8''").append(part.filename);
    } else if (hasFilename) {
      disposition.append("; filename=");
      AppendParameterValue(disposition, part.filename, quote);
    }
    addHeader(lowerCase ? "content-disposition" : "Content-Disposition", disposition);
    if ((part.flags & 8U) != 0) {
      std::erase_if(part.contentType, [](char ch) { return !IsHeaderValueChar(ch); });
      addHeader(lowerCase ? "content-type" : "Content-Type", part.contentType);
    }
    for (auto& [name, value] : part.headers) {
      std::erase_if(name, [](char ch) { return !IsToken(std::string_view(&ch, 1)); });
      std::erase_if(value, [](char ch) { return !IsHeaderValueChar(ch); });
      addHeader(name.empty() ? "X" : name, value);
    }
    partText.append(kCRLF).append(part.value);

    // A part holding the delimiter ends there.
    if (std::string(kCRLF).append(partText).append(delimiter).find(delimiter) != kCRLF.size() + partText.size()) {
      return;
    }
    if (&part != &parts.front()) {
      body.append(delimiter).append(kCRLF);
    }
    body.append(partText);

    snapshot.name = part.name;
    snapshot.hasFilename = hasFilename;
    if (hasFilename) {
      snapshot.filename = part.filename;
    }
    const auto contentTypeIt = std::ranges::find_if(
        snapshot.headers, [](const ReferenceHeader& header) { return EqualIgnoreCase(header.name, "content-type"); });
    if (contentTypeIt != snapshot.headers.end()) {
      snapshot.contentType = contentTypeIt->value;
    }
    snapshot.value = part.value;
  }
  body.append(delimiter).append("--");
  if (trailingCRLF) {
    body.append(kCRLF);
  }

  auto pForm = std::make_unique<MultipartFormData>(ContentTypeOf(boundary, quoteBoundary), body, kNoLimits);
  ASSERT_TRUE(pForm->valid()) << pForm->invalidReason() << "\n" << body;
  EXPECT_EQ(Snapshot(*pForm), expected) << body;
  ExpectCopiesAndMovesKeepTheParts(std::move(pForm));
}

auto BuiltPartDomain() {
  return fuzztest::StructOf<BuiltPart>(
      fuzztest::String().WithMaxSize(16), fuzztest::String().WithMaxSize(16), fuzztest::String().WithMaxSize(16),
      fuzztest::VectorOf(fuzztest::PairOf(fuzztest::String().WithMaxSize(8), fuzztest::String().WithMaxSize(16)))
          .WithMaxSize(3),
      fuzztest::String().WithDictionary(MultipartDictionary()), fuzztest::Arbitrary<uint8_t>());
}

FUZZ_TEST(MultipartFormDataFuzz, BuiltFormsParseBack)
    .WithDomains(BoundaryDomain(), fuzztest::Arbitrary<bool>(), fuzztest::VectorOf(BuiltPartDomain()).WithMaxSize(6),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds([] {
      using Parts = std::vector<BuiltPart>;
      return std::vector<std::tuple<std::string, bool, Parts, bool>>{
          {"TestBoundary", false, Parts{{"field1", "", "", {}, "value-1", 0}}, true},
          {"a;b", true,
           Parts{{"up;load", "report; v2.txt", "text/plain", {{"X-A", " 1 "}}, "pay\r\nload", 1 | 8},
                 {"file", "sample.bin", "", {}, "", 1 | 2 | 4 | 16}},
           false},
      };
    });

// Any Content-Type and body give a consistent form.
void AnyContentTypeAndBody(const std::string& contentType, const std::string& body) {
  ExpectConsistentForm(MultipartFormData(contentType, body), body);
}

FUZZ_TEST(MultipartFormDataFuzz, AnyContentTypeAndBody)
    .WithDomains(fuzztest::String().WithDictionary(std::vector<std::string>{
                     "multipart/form-data", "; boundary=", "boundary=\"b\"", "\"", ";", " "}),
                 fuzztest::String().WithDictionary(MultipartDictionary()))
    .WithSeeds([] {
      std::vector<std::tuple<std::string, std::string>> seeds;
      for (const std::string& bodyTemplate : BodySeeds()) {
        seeds.emplace_back("multipart/form-data; boundary=b", BodyOf(bodyTemplate, "b"));
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet
