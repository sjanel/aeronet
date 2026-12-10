#pragma once

#include <gtest/gtest-printers.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/concatenated-headers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet::test {

// Creates requests for the tests of the code taking an HttpRequestView, outside of a server (its constructor is
// private).
struct HttpRequestViewTestAccess {
  // The status of the parsing of a head not complete yet (see HttpRequestView::initTrySetHead()).
  static constexpr http::StatusCode kStatusNeedMoreData = HttpRequestView::kStatusNeedMoreData;

  // Progress of the parsing of a head received in several reads (see HttpRequestView::initTrySetHead()).
  using HeadParseState = HttpRequestView::HeadParseState;

  // A query parameter (its key as name) or a header field of a HeadSnapshot.
  struct Field {
    auto operator<=>(const Field&) const = default;

    std::string name;
    std::string value;
  };

  // What the parsing of a head produced, to compare the parsings of the same head (received in several parts, in a
  // buffer that moved, or serialized again).
  struct HeadSnapshot {
    bool operator==(const HeadSnapshot&) const = default;

    // Prints the snapshot in the failure messages of GoogleTest.
    friend void PrintTo(const HeadSnapshot& head, std::ostream* os) {
      const auto print = [os](std::string_view str) { *os << ::testing::PrintToString(str); };
      *os << http::MethodToStr(head.method) << ' ';
      print(head.path);
      *os << ' ' << std::string_view(head.version.str().data(), http::Version::kStrLen) << ", authority ";
      print(head.authority);
      *os << ", query";
      for (const auto& [key, value] : head.queryParams) {
        *os << ' ';
        print(key);
        *os << '=';
        print(value);
      }
      *os << ", headers";
      for (const auto& [name, value] : head.headers) {
        *os << ' ';
        print(name);
        *os << ':';
        print(value);
      }
      *os << ", head size " << head.headSpanSize;
    }

    http::Method method{http::Method::GET};
    http::Version version;
    std::string path;
    std::string authority;
    // In the order of the query, duplicates included (see HttpRequestView::queryParamsRange()).
    std::vector<Field> queryParams;
    // Sorted by name.
    std::vector<Field> headers;
    std::size_t headSpanSize{};
  };

  [[nodiscard]] static HttpRequestView Make() { return {}; }

  // Sets the body as received from the transport, before its decompression and its bridge.
  static void SetBody(HttpRequestView& request, std::string_view body) noexcept { request._body = body; }

  // HttpRequestView::initTrySetHead() without telemetry.
  [[nodiscard]] static http::StatusCode InitTrySetHead(HttpRequestView& request, std::span<char> inBuffer,
                                                       HeadParseState& headParseState, RawChars& tmpBuffer,
                                                       uint32_t maxHeaderBytes,
                                                       bool mergeAllowedForUnknownRequestHeaders) {
    return request.initTrySetHead(inBuffer, headParseState, tmpBuffer, maxHeaderBytes,
                                  mergeAllowedForUnknownRequestHeaders, nullptr);
  }

  // HttpRequestView::resumeHeadWaitingForBody(): the head parsed by InitTrySetHead() moved to the start of inBuffer.
  static void ResumeHeadWaitingForBody(HttpRequestView& request, std::span<char> inBuffer) noexcept {
    request.resumeHeadWaitingForBody(inBuffer);
  }

  // What the server does with the request of a connection once it is answered (see HttpRequestView::
  // shrinkAndMaybeClear()).
  static void ShrinkAndMaybeClear(HttpRequestView& request) { request.shrinkAndMaybeClear(); }

  // The head parsed into 'request'.
  [[nodiscard]] static HeadSnapshot Snapshot(const HttpRequestView& request) {
    HeadSnapshot ret{
        request.method(),
        request.version(),
        std::string(request.path()),
        std::string(request.authority()),
        {},
        {},
        request.headSpanSize(),
    };
    for (const auto& [key, value] : request.queryParamsRange()) {
      ret.queryParams.emplace_back(std::string(key), std::string(value));
    }
    for (const auto& [name, value] : request.headers()) {
      ret.headers.emplace_back(std::string(name), std::string(value));
    }
    std::ranges::sort(ret.headers);
    return ret;
  }

  // Parses a copy of 'input', received at once, as the head of the first request of a connection. Returns the status of
  // HttpRequestView::initTrySetHead(): kStatusNeedMoreData if the head is not complete yet.
  [[nodiscard]] static http::StatusCode ParseHead(std::string_view input, uint32_t maxHeaderBytes) {
    RawChars inBuffer(input);
    RawChars tmpBuffer;
    HttpRequestView request;
    HttpRequestView::HeadParseState headParseState = HttpRequestView::HeadParseState::None;
    return request.initTrySetHead(inBuffer, headParseState, tmpBuffer, maxHeaderBytes, true, nullptr);
  }

  // Parses 'inBuffer', a complete head received at once, into 'request', whose responses get 'globalHeaders' and
  // 'compressionState' as in a server. 'request' refers to the three of them. Returns the status of
  // HttpRequestView::initTrySetHead().
  [[nodiscard]] static http::StatusCode ParseHead(HttpRequestView& request, RawChars& inBuffer,
                                                  const ConcatenatedHeaders& globalHeaders,
                                                  CompressionState& compressionState) {
    request._pGlobalHeaders = &globalHeaders;
    request._pCompressionState = &compressionState;
    RawChars tmpBuffer;
    HttpRequestView::HeadParseState headParseState = HttpRequestView::HeadParseState::None;
    static constexpr uint32_t kMaxHeaderBytes = 64U * 1024U;
    return request.initTrySetHead(inBuffer, headParseState, tmpBuffer, kMaxHeaderBytes, true, nullptr);
  }
};

}  // namespace aeronet::test
