#pragma once

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/web-client.hpp"
#include "aeronet/web-page.hpp"

namespace aeronet::test {

// A server of test pages: GET /html?src=<html> answers <html> as a text/html document, GET /js?src=<code> answers
// <code> as a script, so that each test writes its pages and scripts inline without state shared with the server
// thread. Each test file adds its own routes.
inline TestServer MakePageServer() {
  HttpServerConfig cfg;
  cfg.withPort(0).withPollInterval(std::chrono::milliseconds{20});
  TestServer server(std::move(cfg));
  auto router = server.router();
  router.setPath(http::Method::GET, "/html", [](const HttpRequestView& req) {
    return req.makeResponse(req.queryParamValue("src").value_or(""), http::ContentTypeTextHtml);
  });
  router.setPath(http::Method::GET, "/js", [](const HttpRequestView& req) {
    return req.makeResponse(req.queryParamValue("src").value_or(""), "text/javascript");
  });
  return server;
}

// 'str' with every byte other than the unreserved characters of RFC 3986 percent-encoded.
inline std::string PercentEncode(std::string_view str) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string encoded;
  for (const char ch : str) {
    const auto byte = static_cast<unsigned char>(ch);
    if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || ch == '-' ||
        ch == '.' || ch == '_' || ch == '~') {
      encoded.push_back(ch);
    } else {
      encoded.push_back('%');
      encoded.push_back(kHex[byte >> 4U]);
      encoded.push_back(kHex[byte & 0xFU]);
    }
  }
  return encoded;
}

// The base URL of 'server' on 'host'.
inline std::string ServerUrl(const TestServer& server, std::string_view host = "127.0.0.1") {
  return "http://" + std::string(host) + ':' + std::to_string(server.port());
}

// The URL of the document 'html' served by 'server' (see MakePageServer()).
inline std::string PageUrl(const TestServer& server, std::string_view html, std::string_view host = "127.0.0.1") {
  return ServerUrl(server, host) + "/html?src=" + PercentEncode(html);
}

// The path of the script 'code' served by a server of MakePageServer(), relative to its origin.
inline std::string ScriptPath(std::string_view code) { return "/js?src=" + PercentEncode(code); }

// The page of 'url', which must load.
inline WebPage Navigate(WebClient& client, const std::string& url, const NavigateOptions& options = {}) {
  auto page = client.navigate(url, options);
  if (!page) {
    ADD_FAILURE() << url << ": " << ErrcToStr(page.error());
    std::abort();  // the callers dereference the page
  }
  return std::move(*page);
}

// The JSON result of 'script' in 'page', which must not throw.
inline std::string Eval(WebPage& page, std::string_view script) {
  auto result = page.evaluate(script);
  if (!result) {
    ADD_FAILURE() << script << ": " << result.error();
    return {};
  }
  return std::move(*result);
}

// The JSON of the global 'log' of 'page', where the scripts of many tests push what they see.
inline std::string Log(WebPage& page) { return Eval(page, "log"); }

// The JSON of the name of the error thrown by 'script' in 'page', "no error" when it throws none.
inline std::string ErrorName(WebPage& page, std::string_view script) {
  return Eval(page,
              "(() => { try { " + std::string(script) + "; return 'no error'; } catch (e) { return e.name; } })()");
}

// Factor of the steps of the memory limits swept by the tests, which load a page for each of them: a page takes several
// times longer to load on Windows, and the failures do not depend on the platform.
#ifdef AERONET_WINDOWS
inline constexpr std::size_t kMemoryStepFactor = 4;
#else
inline constexpr std::size_t kMemoryStepFactor = 1;
#endif

// Returns the lowest limit of the script memory under which a page sets up, to within 'precision' bytes, or 0 if it
// never does (a test failure). 'loadPage(limit)' returns a negative value when the setup of the page fails.
template <class LoadPage>
std::size_t SetupMemoryLimit(std::size_t precision, LoadPage& loadPage) {
  static constexpr std::size_t kMaxSetup = std::size_t{64} << 20U;
  std::size_t tooLow = 0;
  std::size_t limit = std::size_t{64} << 10U;
  for (; loadPage(limit) < 0; limit *= 2) {
    if (limit > kMaxSetup) {
      ADD_FAILURE() << "the page never sets up";
      return 0;
    }
    tooLow = limit;
  }
  while (limit - tooLow > precision) {
    const std::size_t middle = tooLow + ((limit - tooLow) / 2);
    (loadPage(middle) < 0 ? tooLow : limit) = middle;
  }
  return limit;
}

// Loads a page under growing limits of its script memory, so that each allocation of its scripts fails in turn: by
// steps of 'step' bytes, times kMemoryStepFactor, from the limit under which the page sets up to the one under which
// its scripts complete. 'loadPage(limit)' returns a negative value when the setup of the page fails, 0 when its scripts
// do not complete, a positive value otherwise. Returns the size in bytes of the range swept.
template <class LoadPage>
std::size_t SweepScriptMemory(std::size_t step, LoadPage loadPage) {
  static constexpr std::size_t kMaxSweep = std::size_t{1} << 20U;
  step *= kMemoryStepFactor;
  const std::size_t setup = SetupMemoryLimit(step, loadPage);
  std::size_t swept = 0;
  for (; loadPage(setup + swept) <= 0; swept += step) {
    if (swept > kMaxSweep) {
      ADD_FAILURE() << "the scripts never complete";
      return 0;
    }
  }
  return swept;
}

// A test of a page of 'url', loaded before each test.
class PageTest : public ::testing::Test {
 protected:
  explicit PageTest(const std::string& url) : page(Navigate(client, url)) {}

  // The JSON result of 'script', which must not throw.
  std::string eval(std::string_view script) { return Eval(page, script); }

  // See ErrorName().
  std::string errorName(std::string_view script) { return ErrorName(page, script); }

  WebClient client;
  WebPage page;
};

}  // namespace aeronet::test
