#pragma once

#include <cassert>
#include <string>
#include <string_view>

#include "aeronet/address-space.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/internal/web-session.hpp"
#include "document-url.hpp"
#include "html-node-ops.hpp"
#include "page-request.hpp"

namespace aeronet::internal {

// The URL of the last request sent for 'request' (after the redirects followed), with 'fragment' (never sent, empty or
// starting with '#'), serialized by 'resolver': valid until its next resolution.
[[nodiscard]] std::string_view RequestUrl(UrlResolver& resolver, const HttpRequest& request, std::string_view fragment);

// Whether the pages of 'session' can follow a redirect to 'req', whose URL serialized by the URL parser is 'url': its
// origin is allowed (see WebSession::allows()), and the HTTP client requests the host of this origin. It requests the
// host of a Location as it is written: "%65xample.com", "example.com" for the URL parser, is another name.
[[nodiscard]] bool AllowsRedirect(const WebSession& session, const HttpRequest& req, std::string_view url) noexcept;

// What a page needs from outside its document and its scripts: its requests, its cookies and its storage in the session
// of its WebClient, with the rules that its scripts cannot bypass (allowed origins, CORS, address spaces, HttpOnly
// cookies, quota). Its interface is plain data: no JavaScript value, no node, and nothing of the session.
class PageBroker {
 public:
  // The broker of the document of 'url' (http or https, serialized by the URL parser), served by a server of
  // 'addressSpace'. Counted by its session (WebSession::livePages), which cannot move. Throws std::bad_alloc on memory
  // exhaustion.
  PageBroker(WebSession& session, std::string_view url, AddressSpace addressSpace)
      : _session(session), _url(url), _addressSpace(addressSpace) {
    ++session.livePages;
  }

  PageBroker(const PageBroker&) = delete;
  PageBroker& operator=(const PageBroker&) = delete;
  PageBroker(PageBroker&&) = delete;
  PageBroker& operator=(PageBroker&&) = delete;

  ~PageBroker() { --_session.livePages; }

  // The URL of the document: its cookies are those of its path, and its storage that of its origin.
  [[nodiscard]] const DocumentUrl& documentUrl() const noexcept { return _url; }

  // Changes the URL of the document to 'url', of the same origin.
  void setDocumentUrl(std::string_view url) {
    assert(_url.isSameOrigin(url));
    _url.assign(url);
  }

  // The address space of the server of the document: its requests and navigations reach only the servers of this
  // address space or of a more public one (see PageRequestContext::addressSpace).
  [[nodiscard]] AddressSpace addressSpace() const noexcept { return _addressSpace; }

  // --- Requests ---

  // Whether the page can request the origin of the URL 'url' (see WebSession::allows()).
  [[nodiscard]] bool allows(std::string_view url) const noexcept { return _session.allows(url); }

  // Why 'request' is refused before anything is sent (the message of a TypeError), empty when it is not: its URL, an
  // origin that the page cannot request, a method, a body or headers that its mode or the HTTP client do not take.
  [[nodiscard]] std::string refusal(const PageRequest& request) const;

  // Sends 'request', not refused (see refusal()), with the rules of the Fetch Standard: its Origin and its Referer, the
  // CORS preflights it needs, at its URL and after a redirect to another origin, the rules of each redirect, and the
  // CORS check of the response of another origin in the cors mode. Throws std::bad_alloc on memory exhaustion.
  [[nodiscard]] PageFetchResult fetch(const PageRequest& request);

  // --- document.cookie ---

  [[nodiscard]] std::string documentCookie() const;

  // Stores the cookie assigned by a script: a refused one is ignored, as browsers do.
  void setDocumentCookie(std::string_view cookie);

  // --- localStorage and sessionStorage, of the origin of the document ---

  // Valid until the next access to a storage.
  [[nodiscard]] const StorageArea& storage(StorageType type) const { return area(type); }

  // See StorageArea.
  [[nodiscard]] bool setStorageItem(StorageType type, std::string_view key, std::string_view value) {
    return area(type).set(key, value);
  }

  void removeStorageItem(StorageType type, std::string_view key) { area(type).remove(key); }

  void clearStorage(StorageType type) { area(type).clear(); }

 private:
  [[nodiscard]] StorageArea& area(StorageType type) const {
    return (type == StorageType::Local ? _session.localStorage : _session.sessionStorage).area(_url.origin());
  }

  WebSession& _session;
  DocumentUrl _url;
  AddressSpace _addressSpace;
};

}  // namespace aeronet::internal
