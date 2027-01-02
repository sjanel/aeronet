// WebClientConfig::allowedOrigins: the documents, scripts, modules, requests and redirects of the other origins, none
// of which is sent. The allowed server and the other one differ by their ports; through a forward proxy, the names of
// the hosts tell the origins.
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-client.hpp"
#include "aeronet/web-page.hpp"
#include "web-test-util.hpp"

namespace aeronet {
namespace {

// The requests received by gOther, whatever their path.
std::atomic<int> gOtherRequests{0};

// A page server with /text, and /redirect to its 'to' query parameter, which consent to the requests of every origin.
test::TestServer MakeServer(bool countRequests) {
  test::TestServer server = test::MakePageServer();
  auto router = server.router();
  if (countRequests) {
    router.addRequestMiddleware([](HttpRequestView& /*req*/) {
      ++gOtherRequests;
      return MiddlewareResult::Continue();
    });
  }
  static constexpr auto kAllowEveryOrigin = [](HttpResponse& resp) {
    resp.headerAddLine("access-control-allow-origin", "*");
    resp.headerAddLine("access-control-allow-methods", "PUT");
    resp.headerAddLine("access-control-allow-headers", "x-test");
  };
  router.setPath(http::Method::GET | http::Method::PUT | http::Method::POST | http::Method::OPTIONS, "/text",
                 [](const HttpRequestView& req) {
                   HttpResponse resp = req.makeResponse("text", http::ContentTypeTextPlain);
                   kAllowEveryOrigin(resp);
                   return resp;
                 });
  router.setPath(http::Method::GET | http::Method::PUT, "/redirect", [](const HttpRequestView& req) {
    HttpResponse resp = req.makeResponse(http::StatusCodeTemporaryRedirect);
    resp.location(req.queryParamValue("to").value_or("/"));
    kAllowEveryOrigin(resp);
    return resp;
  });
  return server;
}

// NOLINTBEGIN(bugprone-throwing-static-initialization)
test::TestServer gServer = MakeServer(false);
test::TestServer gOther = MakeServer(true);
// NOLINTEND(bugprone-throwing-static-initialization)
const test::ResetBeforeEachTest resetServer(gServer);
const test::ResetBeforeEachTest resetOther(gOther);

WebClientConfig Config(std::initializer_list<std::string_view> allowedOrigins) {
  WebClientConfig config;
  config.allowedOrigins = allowedOrigins;
  // A JavaScript call takes much more native stack with the sanitizers (see WebNetworkTest).
  config.maxScriptStackSize = std::size_t{4} << 20U;
  return config;
}

std::string Quoted(std::string_view url) { return "'" + std::string(url) + "'"; }

// The URL of a redirect of the allowed server to 'target'.
std::string RedirectUrl(std::string_view target) {
  return test::ServerUrl(gServer) + "/redirect?to=" + test::PercentEncode(target);
}

// The URL of the script 'code' on 'server'.
std::string ScriptUrl(const test::TestServer& server, std::string_view code) {
  return test::ServerUrl(server) + test::ScriptPath(code);
}

class WebAllowedOriginsTest : public ::testing::Test {
 protected:
  void SetUp() override { gOtherRequests = 0; }

  void TearDown() override { EXPECT_EQ(gOtherRequests, 0); }

  // The page of the allowed server of the document 'html', once its timers and requests are done.
  WebPage load(std::string_view html) {
    return test::Navigate(client, test::PageUrl(gServer, html), {.until = LoadState::NetworkIdle});
  }

  WebClient client{Config({test::ServerUrl(gServer)})};
};

TEST(WebAllowedOriginsConfigTest, Entries) {
  for (const std::string_view origin : {
           "https://example.com",
           "http://example.com",
           "https://example.com:8443",
           "http://localhost:8080",
           "http://127.0.0.1:8080",
           "http://[::1]:8080",
           "https://xn--mnchen-3ya.example",
           "https://*.example.com",
           "https://*.example.com:8443",
       }) {
    EXPECT_NO_THROW(Config({origin}).validate()) << origin;
  }
  for (const std::string_view origin : {
           "",
           "*",
           "example.com",
           "//example.com",
           "ftp://example.com",
           "file:///etc",
           "https://",
           "https://Example.com",
           "HTTPS://example.com",
           "https://example.com/",
           "https://example.com/path",
           "https://example.com?q",
           "https://example.com:443",
           "https://example.com:0",
           "https://user@example.com",
           "https://m\xC3\xBCnchen.example",
           "http://127.1",
           " https://example.com",
           "https://*",
           "https://*example.com",
           "https://*.*.example.com",
           "https://www.*.example.com",
           "https://www*.example.com",
       }) {
    EXPECT_THROW(Config({"https://example.com", origin}).validate(), std::invalid_argument) << origin;
  }
}

TEST_F(WebAllowedOriginsTest, Documents) {
  const std::string otherPage = test::PageUrl(gOther, "<p>");
  EXPECT_EQ(client.navigate(otherPage).error(), WebErrc::originNotAllowed);
  EXPECT_EQ(client.navigate(RedirectUrl(otherPage)).error(), WebErrc::originNotAllowed);
  // A chain that leaves the allowed origin after a redirect within it.
  EXPECT_EQ(client.navigate(RedirectUrl(RedirectUrl(otherPage))).error(), WebErrc::originNotAllowed);
  for (const std::string& html : {
           "<script>location.href = " + Quoted(otherPage) + "</script>",
           "<meta http-equiv=refresh content='0; url=" + otherPage + "'>",
           "<script>location.href = " + Quoted(RedirectUrl(otherPage)) + "</script>",
       }) {
    EXPECT_EQ(client.navigate(test::PageUrl(gServer, html)).error(), WebErrc::originNotAllowed) << html;
  }

  const std::string reached = test::PageUrl(gServer, "<p id=reached>");
  EXPECT_TRUE(test::Navigate(client, RedirectUrl(reached)).document().querySelector("#reached"));
}

TEST_F(WebAllowedOriginsTest, ClassicScripts) {
  const std::string otherScript = ScriptUrl(gOther, "log.push('other')");
  WebPage page = load("<script>log = []</script><script src='" + otherScript +
                      "' onerror='log.push(\"parser\")'></script><script src='" + RedirectUrl(otherScript) +
                      "' onerror='log.push(\"redirected\")'></script><script>const s = "
                      "document.createElement('script'); s.onerror = () => log.push('inserted'); s.src = " +
                      Quoted(otherScript) + "; document.head.append(s);</script>");
  EXPECT_EQ(test::Log(page), R"(["parser","redirected","inserted"])");
}

// A script keeps its URL after a redirect, whose check resolves another one.
TEST_F(WebAllowedOriginsTest, RedirectedClassicScript) {
  const std::string scriptUrl = RedirectUrl(ScriptUrl(gServer, "throw new Error('thrown')"));
  WebPage page = load("<script src='" + scriptUrl + "'></script>");
  ASSERT_EQ(page.uncaughtErrors().size(), 1U);
  EXPECT_TRUE(page.uncaughtErrors().front().contains(scriptUrl)) << page.uncaughtErrors().front();
}

TEST_F(WebAllowedOriginsTest, Modules) {
  const std::string otherModule = ScriptUrl(gOther, "log.push('other')");
  const std::string redirected = RedirectUrl(otherModule);
  WebPage page = load("<script>log = []</script><script type=module src='" + otherModule +
                      "' onerror='log.push(\"root\")'></script><script type=module onerror='log.push(\"static\")'>"
                      "import " +
                      Quoted(otherModule) + "; log.push('run')</script><script type=module>for (const url of [" +
                      Quoted(otherModule) + ", " + Quoted(redirected) +
                      "]) await import(url).catch(e => log.push(e.message))</script>");
  EXPECT_EQ(test::Log(page), R"(["root","static","Failed to fetch module ')" + otherModule +
                                 R"(': its origin is not in WebClientConfig::allowedOrigins",)" +
                                 R"("Failed to fetch module ')" + redirected +
                                 R"(': redirected to an origin that is not in WebClientConfig::allowedOrigins"])");
}

TEST_F(WebAllowedOriginsTest, RequestsOfTheScripts) {
  const std::string otherText = test::ServerUrl(gOther) + "/text";
  const std::string put = ", { method: 'PUT', headers: { 'X-Test': '1' } })";
  WebPage page = load("<script>log = []; const message = e => e.message; (async () => { log.push(await fetch(" +
                      Quoted(otherText) + ").catch(message), await fetch(" + Quoted(otherText) + put +
                      ".catch(message), await fetch(" + Quoted(RedirectUrl(otherText)) +
                      ").catch(message), await fetch(" + Quoted(RedirectUrl(otherText)) + put +
                      ".catch(message), await fetch(" + Quoted(otherText) + ", { mode: 'no-cors' }).catch(message));" +
                      "const sync = new XMLHttpRequest(); sync.open('GET', " + Quoted(otherText) +
                      ", false); try { sync.send(); } catch (e) { log.push(e.name); }"
                      "const xhr = new XMLHttpRequest(); xhr.onerror = () => log.push('xhr'); xhr.open('GET', " +
                      Quoted(otherText) + "); xhr.send(); navigator.sendBeacon(" + Quoted(otherText) +
                      ", 'b'); log.push(await fetch('/text').then(r => r.text())); })()</script>");
  const std::string refused =
      "\"Failed to fetch '" + otherText + "': its origin is not in WebClientConfig::allowedOrigins\"";
  const std::string redirected = "\"redirected to an origin that is not in WebClientConfig::allowedOrigins\"";
  EXPECT_EQ(test::Log(page), "[" + refused + "," + refused + "," + redirected + "," + redirected + "," + refused +
                                 R"(,"NetworkError","xhr","text"])");
}

// The requests refused before they are sent do not count in WebClientConfig::maxRequests: those of fetch(), import()
// and of the inserted scripts, classic and module.
TEST_F(WebAllowedOriginsTest, RefusedRequestsAreNotCounted) {
  WebClientConfig config = Config({test::ServerUrl(gServer)});
  config.maxRequests = 1;
  WebClient limited(config);
  const std::string otherScript = Quoted(ScriptUrl(gOther, "0"));
  const std::string html =
      "<script>const refused = type => new Promise(done => { const s = document.createElement('script'); s.type = "
      "type; "
      "s.onerror = done; s.src = " +
      otherScript + "; document.head.append(s); }); fetch(" + Quoted(test::ServerUrl(gOther) + "/text") +
      ").catch(() => import(" + otherScript +
      ")).catch(() => refused('')).then(() => refused('module')).then(() => fetch('/text')).then(r => r.text(), e => "
      "e.message).then(t => { out = t; })</script>";
  WebPage page = test::Navigate(limited, test::PageUrl(gServer, html), {.until = LoadState::NetworkIdle});
  EXPECT_EQ(test::Eval(page, "out"), R"("text")");
}

TEST(WebAllowedOriginsSeveralTest, EachEntryIsAllowed) {
  gOtherRequests = 0;
  WebClient client(Config({test::ServerUrl(gServer), test::ServerUrl(gOther)}));
  const std::string html = "<script>fetch(" + Quoted(test::ServerUrl(gOther) + "/text") +
                           ").then(r => r.text()).then(t => { out = t; })" + "</script>";
  WebPage page = test::Navigate(client, test::PageUrl(gServer, html), {.until = LoadState::NetworkIdle});
  EXPECT_EQ(test::Eval(page, "out"), R"("text")");
  EXPECT_EQ(gOtherRequests, 1);
}

// A '*' stands for the subdomains at any depth, of the same scheme and port. The test server is the forward proxy: it
// serves every host.
TEST(WebAllowedOriginsWildcardTest, Subdomains) {
  WebClientConfig config = Config({"http://*.example.invalid", "http://exact.invalid"});
  config.http.withProxy(test::ServerUrl(gServer));
  WebClient client(config);
  for (const std::string_view origin : {
           "http://www.example.invalid",
           "http://a.b.example.invalid",
           "http://WWW.Example.invalid",
           "http://exact.invalid:80",
       }) {
    EXPECT_TRUE(client.navigate(std::string(origin) + "/html")) << origin;
  }
  for (const std::string_view origin : {
           "http://example.invalid",
           "http://notexample.invalid",
           "http://www.example.invalid:8080",
           "http://www.example.invalid.",
           "http://www.example.invalid.evil.invalid",
           "http://www.exact.invalid",
           "https://www.example.invalid",
       }) {
    EXPECT_EQ(client.navigate(std::string(origin) + "/html").error(), WebErrc::originNotAllowed) << origin;
  }
}

// The HTTP client requests the host of a Location as it is written: one that only the URL parser reads as an allowed
// host is refused. The test server is the forward proxy, which would receive the request.
TEST(WebAllowedOriginsWildcardTest, RedirectToAnEncodedHost) {
  WebClientConfig config = Config({"http://example.invalid", "http://[::1]"});
  config.http.withProxy(test::ServerUrl(gServer));
  WebClient client(config);
  const auto redirect = [](std::string_view target) {
    return "http://example.invalid/redirect?to=" + test::PercentEncode(target);
  };
  const std::string encodedHost = "http://%65xample.invalid";
  EXPECT_EQ(client.navigate(redirect(encodedHost + "/html")).error(), WebErrc::originNotAllowed);
  EXPECT_TRUE(client.navigate(redirect("http://EXAMPLE.invalid/html")));
  EXPECT_TRUE(client.navigate("http://[::1]/redirect?to=" + test::PercentEncode("http://[::1]/html")));

  const std::string html = "<script>log = []</script><script src='" +
                           redirect(encodedHost + test::ScriptPath("log.push('run')")) +
                           "' onerror='log.push(\"error\")'></script><script>fetch(" +
                           Quoted(redirect(encodedHost + "/text")) + ").catch(e => log.push(e.message))</script>";
  WebPage page = test::Navigate(client, "http://example.invalid/html?src=" + test::PercentEncode(html),
                                {.until = LoadState::NetworkIdle});
  EXPECT_EQ(test::Log(page), R"(["error","redirected to an origin that is not in WebClientConfig::allowedOrigins"])");
}

}  // namespace
}  // namespace aeronet
