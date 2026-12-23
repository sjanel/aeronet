#include "aeronet/multipart-form-data.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <span>
#include <string_view>

#include "aeronet/header-value-parameters.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {
namespace {

constexpr std::string_view kMultipartMediaType{"multipart/form-data"};

struct ContentDispositionInfo {
  std::string_view name;
  std::string_view filename;
  std::string_view invalidReason;
  bool hasFilename{false};
};

ContentDispositionInfo ParseContentDisposition(std::string_view headerValue) {
  ContentDispositionInfo ret;

  headerValue = TrimOws(headerValue);

  if (headerValue.empty()) {
    ret.invalidReason = "multipart part missing Content-Disposition value";
    return ret;
  }

  http::HeaderParametersIterator parameters(headerValue);
  const std::string_view type = parameters.firstElement();
  if (type.empty()) {
    ret.invalidReason = "multipart part invalid Content-Disposition parameter";
    return ret;
  }

  while (parameters.hasNext()) {
    const http::HeaderParameter parameter = parameters.next();
    if (!parameter.hasValue()) {
      // An empty parameter (consecutive semicolons) or one without '=' is malformed
      ret.invalidReason = "multipart part invalid Content-Disposition parameter";
      return ret;
    }
    if (CaseInsensitiveEqual(parameter.name, "name")) {
      ret.name = parameter.value;
    } else if (CaseInsensitiveEqual(parameter.name, "filename")) {
      ret.filename = parameter.value;
      ret.hasFilename = true;
    } else if (CaseInsensitiveEqual(parameter.name, "filename*")) {
      // RFC 5987 style: charset'lang'value. We only support the simplest utf-8''value case.
      const std::string_view value = parameter.value;
      auto firstTick = value.find('\'');
      if (firstTick == std::string_view::npos) {
        ret.invalidReason = "multipart part invalid Content-Disposition filename* parameter";
        return ret;
      }

      auto secondTick = value.find('\'', firstTick + 1);
      // If the pattern isn't charset'lang'value (i.e., both ticks present and payload after), it's malformed.
      if (secondTick == std::string_view::npos || secondTick + 1 >= value.size()) {
        ret.invalidReason = "multipart part invalid Content-Disposition filename* parameter";
        return ret;
      }
      ret.filename = value.substr(secondTick + 1);
      ret.hasFilename = true;
    }
  }

  if (!CaseInsensitiveEqual(type, "form-data")) {
    ret.invalidReason = "multipart part must have Content-Disposition: form-data";
  } else if (ret.name.empty()) {
    ret.invalidReason = "multipart part missing name parameter";
  }
  return ret;
}

std::string_view ExtractBoundary(std::string_view contentType) {
  http::HeaderParametersIterator parameters(contentType);
  if (!CaseInsensitiveEqual(parameters.firstElement(), kMultipartMediaType)) {
    return {};
  }
  while (parameters.hasNext()) {
    const http::HeaderParameter parameter = parameters.next();
    if (parameter.hasValue() && CaseInsensitiveEqual(parameter.name, "boundary")) {
      return parameter.value;
    }
  }
  return {};
}

std::string_view AppendHeader(std::string_view line, const MultipartFormDataOptions& options, std::size_t headerCount,
                              vector<MultipartHeaderView>& headers) {
  auto colon = line.find(':');
  if (colon == std::string_view::npos) {
    return "multipart part header missing colon";
  }
  auto name = TrimOws(line.substr(0, colon));
  if (name.empty()) {
    return "multipart part header missing name";
  }
  auto value = TrimOws(line.substr(colon + 1));
  if (options.maxHeadersPerPart != 0 && headerCount >= options.maxHeadersPerPart) {
    return "multipart part exceeds header limit";
  }
  headers.emplace_back(name, value);
  return {};
}

// Appends the headers of a part to 'headers', from their lines (without the empty line ending them).
std::string_view AppendHeaders(std::string_view headerBlock, const MultipartFormDataOptions& options,
                               vector<MultipartHeaderView>& headers) {
  const std::size_t firstHeaderPos = headers.size();
  while (!headerBlock.empty()) {
    const auto lineEnd = headerBlock.find(http::CRLF);
    const std::string_view line = headerBlock.substr(0, lineEnd);
    headerBlock.remove_prefix(lineEnd == std::string_view::npos ? headerBlock.size() : lineEnd + http::CRLF.size());
    // No empty line before the end of the headers.
    assert(!line.empty());
    const std::string_view reason = AppendHeader(line, options, headers.size() - firstHeaderPos, headers);
    if (!reason.empty()) {
      return reason;
    }
  }
  return {};
}

// The first header named 'name', nullptr if none.
const MultipartHeaderView* FindHeader(std::span<const MultipartHeaderView> headers, std::string_view name) noexcept {
  const auto it = std::ranges::find_if(
      headers, [name](const MultipartHeaderView& header) { return CaseInsensitiveEqual(header.name, name); });
  return it == headers.end() ? nullptr : &*it;
}

constexpr std::string_view kDoubleDash{"--"};
// A part runs up to the next delimiter: CRLF "--" boundary (RFC 2046 §5.1.1).
constexpr std::string_view kDelimiterPrefix{"\r\n--"};

// Removes the delimiter line before the first part from the start of 'body'.
std::string_view SkipFirstDelimiter(std::string_view boundary, std::string_view& body) {
  if (!body.starts_with(kDoubleDash) || !body.substr(kDoubleDash.size()).starts_with(boundary)) {
    return "multipart body missing starting boundary";
  }
  body.remove_prefix(kDoubleDash.size() + boundary.size());
  if (!body.starts_with(http::CRLF)) {
    return "multipart boundary not followed by CRLF";
  }
  body.remove_prefix(http::CRLF.size());
  return {};
}

// The position of the first delimiter in 'body', npos if none.
std::size_t FindDelimiter(std::string_view body, std::string_view boundary) noexcept {
  std::size_t pos = body.find(kDelimiterPrefix);
  while (pos != std::string_view::npos && !body.substr(pos + kDelimiterPrefix.size()).starts_with(boundary)) {
    pos = body.find(kDelimiterPrefix, pos + kDelimiterPrefix.size());
  }
  return pos;
}

}  // namespace

std::string_view MultipartFormData::Part::headerValueOrEmpty(std::string_view key) const noexcept {
  const MultipartHeaderView* pHeader = FindHeader(headers(), key);
  return pHeader == nullptr ? std::string_view{} : pHeader->value;
}

const MultipartFormData::Part* MultipartFormData::part(std::string_view name) const noexcept {
  const auto it = std::ranges::find_if(_parts, [name](const Part& part) { return part.name == name; });
  return it == _parts.end() ? nullptr : &*it;
}

vector<std::reference_wrapper<const MultipartFormData::Part>> MultipartFormData::parts(std::string_view name) const {
  vector<std::reference_wrapper<const Part>> matches;
  std::ranges::copy_if(_parts, std::back_inserter(matches), [&](const Part& part) { return part.name == name; });
  return matches;
}

MultipartFormData::MultipartFormData(std::string_view contentTypeHeader, std::string_view body,
                                     MultipartFormDataOptions options) {
  _invalidReason = parse(contentTypeHeader, body, options);
  if (_invalidReason.empty()) {
    pointPartsToHeaders();
  } else {
    _parts.clear();
    _headers.clear();
  }
}

MultipartFormData::MultipartFormData(const MultipartFormData& other)
    : _parts(other._parts), _headers(other._headers), _invalidReason(other._invalidReason) {
  pointPartsToHeaders();
}

MultipartFormData& MultipartFormData::operator=(const MultipartFormData& other) {
  if (this != &other) {
    _parts = other._parts;
    _headers = other._headers;
    _invalidReason = other._invalidReason;
    pointPartsToHeaders();
  }
  return *this;
}

void MultipartFormData::pointPartsToHeaders() noexcept {
  const MultipartHeaderView* pHeaders = _headers.data();
  for (Part& part : _parts) {
    part._pHeaders = pHeaders;
    pHeaders += part._headerCount;
  }
}

std::string_view MultipartFormData::parse(std::string_view contentTypeHeader, std::string_view body,
                                          const MultipartFormDataOptions& options) {
  const std::string_view boundary = ExtractBoundary(contentTypeHeader);
  if (boundary.empty()) {
    return "multipart/form-data boundary missing";
  }
  if (const std::string_view reason = SkipFirstDelimiter(boundary, body); !reason.empty()) {
    return reason;
  }

  while (true) {
    if (options.maxParts != 0 && _parts.size() >= options.maxParts) {
      return "multipart exceeds part limit";
    }

    const std::size_t partSize = FindDelimiter(body, boundary);
    if (partSize == std::string_view::npos) {
      return "multipart part missing closing boundary";
    }
    if (const std::string_view reason = parsePart(body.substr(0, partSize), options); !reason.empty()) {
      return reason;
    }
    body.remove_prefix(partSize + kDelimiterPrefix.size() + boundary.size());

    const bool finalBoundary = body.starts_with(kDoubleDash);
    if (finalBoundary) {
      body.remove_prefix(kDoubleDash.size());
    }
    if (body.starts_with(http::CRLF)) {
      body.remove_prefix(http::CRLF.size());
    } else if (!body.empty() && !finalBoundary) {
      return "multipart boundary missing CRLF";
    }
    if (finalBoundary) {
      return body.empty() || body == http::CRLF ? std::string_view{} : "multipart data after final boundary";
    }
  }
}

std::string_view MultipartFormData::parsePart(std::string_view partBytes, const MultipartFormDataOptions& options) {
  // Its header lines end at its first empty line, which may be its first line (no headers).
  const std::size_t headerEnd = partBytes.starts_with(http::CRLF) ? 0 : partBytes.find(http::DoubleCRLF);
  if (headerEnd == std::string_view::npos) {
    return "multipart part missing header terminator";
  }

  const std::size_t firstHeaderPos = _headers.size();
  if (const std::string_view reason = AppendHeaders(partBytes.substr(0, headerEnd), options, _headers);
      !reason.empty()) {
    return reason;
  }

  Part& part = _parts.emplace_back();
  part._headerCount = SafeCast<uint32_t>(_headers.size() - firstHeaderPos);
  part._pHeaders = _headers.data() + firstHeaderPos;  // until the next header is stored

  const MultipartHeaderView* pContentDisposition = FindHeader(part.headers(), http::ContentDisposition);
  if (pContentDisposition == nullptr) {
    return "multipart part missing Content-Disposition header";
  }
  const ContentDispositionInfo cdInfo = ParseContentDisposition(pContentDisposition->value);
  if (!cdInfo.invalidReason.empty()) {
    return cdInfo.invalidReason;
  }
  part.name = cdInfo.name;
  part.filename = cdInfo.filename;
  part._hasFileName = cdInfo.hasFilename;
  part.contentType = part.headerValueOrEmpty(http::ContentType);
  part.value = partBytes.substr(headerEnd == 0 ? http::CRLF.size() : headerEnd + http::DoubleCRLF.size());

  if (options.maxPartSizeBytes != 0 && part.value.size() > options.maxPartSizeBytes) {
    return "multipart part exceeds size limit";
  }
  return {};
}

}  // namespace aeronet
