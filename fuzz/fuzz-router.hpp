#pragma once

#include <algorithm>
#include <compare>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

// The routes of the servers of the pipeline fuzz tests (HTTP/1.1 and HTTP/2), answering what they parsed of their
// requests.
namespace aeronet::fuzz {

// A header or trailer field of a request, sorted by name then value.
struct FieldView {
  auto operator<=>(const FieldView&) const = default;

  std::string_view name;
  std::string_view value;
};

// What the server parsed of a request: its method, target, header fields (but the ones named 'skippedFields') and
// trailers (sorted), and body.
inline std::string Describe(const HttpRequestView& req, std::string_view body,
                            std::span<const std::string_view> skippedFields = {}) {
  std::string out(http::MethodToStr(req.method()));
  out.append(" ").append(req.path());
  for (const auto& [key, value] : req.queryParamsRange()) {
    out.append(" q:").append(key).append("=").append(value);
  }
  std::vector<FieldView> fields;
  const auto appendSorted = [&fields, &out, skippedFields](const auto& fieldRange, std::string_view prefix) {
    fields.clear();
    for (const auto& [name, value] : fieldRange) {
      if (!std::ranges::contains(skippedFields, name)) {
        fields.emplace_back(name, value);
      }
    }
    std::ranges::sort(fields);
    for (const FieldView& field : fields) {
      out.append(prefix).append(field.name).append(":").append(field.value);
    }
  };
  appendSorted(req.headers(), " h:");
  appendSorted(req.trailers(), " t:");
  out.append(" b:").append(body);
  return out;
}

// The routes of the fuzzed server, answering what they parsed of their requests: a handler, a streaming handler and an
// async handler reading its body as it is received.
inline Router FuzzRouter() {
  Router router;
  router.setPath(http::kAllMethods, "/echo",
                 [](const HttpRequestView& req) { return HttpResponse(Describe(req, req.body())); });
  router.setPath(http::kAllMethods, "/stream",
                 StreamingHandler{[](const HttpRequestView& req, HttpResponseWriter& writer) {
                   const std::string description = Describe(req, req.body());
                   writer.status(http::StatusCodeOK);
                   writer.writeBody(std::string_view(description).substr(0, description.size() / 2U));
                   writer.writeBody(std::string_view(description).substr(description.size() / 2U));
                   writer.trailerAddLine("x-size", std::string_view(std::to_string(description.size())));
                   writer.end();
                 }});
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setPath(http::kAllMethods, "/async", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    std::string body;
    while (req.hasMoreBody()) {
      const std::string_view chunk = co_await req.readBodyAsync();
      if (chunk.empty()) {
        break;
      }
      body.append(chunk);
    }
    co_return HttpResponse(Describe(req, body));
  });
#endif
  return router;
}

}  // namespace aeronet::fuzz
