#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-constants.hpp"
#include "page.hpp"

namespace aeronet::fuzz {

// The URL of the pages of the fuzz tests, which no test requests.
inline constexpr std::string_view kPageUrl = "https://example.com/dir/page?q=1#top";

// A JavaScript string literal of 'utf8', that can be in a <script> element too.
inline std::string JsString(std::string_view utf8) {
  static constexpr std::string_view kHexDigits = "0123456789abcdef";
  std::string literal = "'";
  for (const char ch : utf8) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 0x20U || ch == '\'' || ch == '\\' || ch == '<') {
      literal.append("\\x");
      literal.push_back(kHexDigits[byte >> 4U]);
      literal.push_back(kHexDigits[byte & 0xFU]);
    } else {
      literal.push_back(ch);
    }
  }
  literal.push_back('\'');
  return literal;
}

// The configuration of the pages: a JavaScript call takes about 70 KiB of native stack with the sanitizers, more than
// the default stack holds.
inline WebClientConfig PageConfig() {
  WebClientConfig config;
  config.maxScriptStackSize = std::size_t{4} << 20U;
  return config;
}

// Gives 'session' the bytecode of the prelude, compiled once: its compilation takes half of the setup of a page.
inline void UseCompiledPrelude(internal::WebSession& session) {
  static const internal::WebSession& compiled = [] -> const internal::WebSession& {
    static internal::WebSession first(PageConfig());
    internal::Page page(first, kPageUrl, http::StatusCodeOK, {}, "text/html", AddressSpace::Public);
    // One global of each lazy part.
    static_cast<void>(page.evaluate("[fetch, matchMedia, DOMParser, Intl].length", std::chrono::seconds{10}));
    return first;
  }();
  session.preludeBytecode.assign(compiled.preludeBytecode.data(), compiled.preludeBytecode.size());
  for (std::size_t part = 0; part < internal::kNbLazyPreludes; ++part) {
    const RawBytes& bytecode = compiled.lazyPreludeBytecode[part];
    session.lazyPreludeBytecode[part].assign(bytecode.data(), bytecode.size());
  }
}

}  // namespace aeronet::fuzz
