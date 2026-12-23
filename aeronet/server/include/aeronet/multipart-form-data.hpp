#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <type_traits>

#include "aeronet/vector.hpp"

namespace aeronet {

struct MultipartFormDataOptions {
  std::size_t maxParts{128};
  std::size_t maxHeadersPerPart{32};
  std::size_t maxPartSizeBytes{32ULL * 1024ULL * 1024ULL};
};

struct MultipartHeaderView {
  std::string_view name;
  std::string_view value;
};

class MultipartFormData {
 public:
  // Default constructor creates an empty MultipartFormData
  MultipartFormData() noexcept = default;

  // Parse multipart/form-data from the given content-type header and body without throwing on malformed input
  MultipartFormData(std::string_view contentTypeHeader, std::string_view body, MultipartFormDataOptions options = {});

  // Copies have parts of their own, still views of the same body.
  MultipartFormData(const MultipartFormData& other);
  MultipartFormData(MultipartFormData&&) noexcept = default;
  MultipartFormData& operator=(const MultipartFormData& other);
  MultipartFormData& operator=(MultipartFormData&&) noexcept = default;
  ~MultipartFormData() = default;

  struct Part {
    // Get all headers associated with this part
    [[nodiscard]] std::span<const MultipartHeaderView> headers() const noexcept { return {_pHeaders, _headerCount}; }

    // Get the value of the specified header, or an empty string_view if not present
    [[nodiscard]] std::string_view headerValueOrEmpty(std::string_view key) const noexcept;

    // Returns true if 'filename' has been set. Use it to remove ambiguity of 'filename' field presence when it is
    // empty.
    [[nodiscard]] bool hasFilename() const noexcept { return _hasFileName; }

    std::string_view name;
    std::string_view filename;
    std::string_view contentType;
    std::string_view value;

   private:
    friend class MultipartFormData;

    const MultipartHeaderView* _pHeaders{nullptr};  // in the headers of the form
    uint32_t _headerCount{0};
    bool _hasFileName{false};
  };

  // Get all parsed parts
  [[nodiscard]] std::span<const Part> parts() const noexcept { return _parts; }

  // Check if any parts were parsed
  [[nodiscard]] bool empty() const noexcept { return _parts.empty(); }

  // Get the first part with the given name, or nullptr if not found
  [[nodiscard]] const Part* part(std::string_view name) const noexcept;

  // Get all parts with the given name
  [[nodiscard]] vector<std::reference_wrapper<const Part>> parts(std::string_view name) const;

  // Check if the MultipartFormData was successfully parsed
  [[nodiscard]] bool valid() const noexcept { return _invalidReason.empty(); }

  // If not valid(), get the reason for invalidity
  [[nodiscard]] std::string_view invalidReason() const noexcept { return _invalidReason; }

  using trivially_relocatable = std::true_type;

 private:
  // Returns the reason why the form is invalid, empty if it is valid.
  std::string_view parse(std::string_view contentTypeHeader, std::string_view body,
                         const MultipartFormDataOptions& options);

  // Same for a part, without the delimiters around it, that it appends to _parts.
  std::string_view parsePart(std::string_view partBytes, const MultipartFormDataOptions& options);

  // Points each part to its headers, stored in order in _headers.
  void pointPartsToHeaders() noexcept;

  vector<Part> _parts;
  vector<MultipartHeaderView> _headers;
  std::string_view _invalidReason;  // empty if valid
};

}  // namespace aeronet
