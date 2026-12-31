#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

#include "aeronet/city-hash.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/object-pool.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"

namespace aeronet {

namespace internal {
struct ServerContext;
}

// Serves files from a fixed root directory with RFC 9110 range and conditional-request semantics.
// Can be used as a RequestHandler callable handler in Router.
class StaticFileHandler {
 public:
  explicit StaticFileHandler(std::filesystem::path rootDirectory, StaticFileConfig config = {});

  StaticFileHandler(const StaticFileHandler& rhs);
  StaticFileHandler(StaticFileHandler&&) noexcept = default;
  StaticFileHandler& operator=(const StaticFileHandler& rhs);
  StaticFileHandler& operator=(StaticFileHandler&&) noexcept = default;

  /// Build a response for the given request. Only GET and HEAD are served.
  /// Registered as such in the router, this handler does not wait for the disk: the server lists the directories, and
  /// loads the files that may not be in the page cache (Linux and Windows), in the background first (see
  /// HttpServerConfig::maxFileLoadThreads). Called by another handler, it waits.
  [[nodiscard]] HttpResponse operator()(const HttpRequestView& request) const;

 private:
  friend struct internal::ServerContext;

  struct CacheNode;
  struct Loaded;
  struct Loader;

  // How to know whether the page cache holds a file: from File::readLoadedAt(), from the recent loads if it cannot
  // tell, or the file is just read.
  enum class LoadQuery : std::uint8_t { PageCache, RecentLoads, None };

  enum class ConditionalOutcome : std::uint8_t { None, NotModified, PreconditionFailed };

  // Maximum size of a strong ETag value ("<hex-size>-<hex-nanos>"), quotes included.
  static constexpr std::size_t kMaxHexChars = sizeof(std::uint64_t) * 2;
  static constexpr std::size_t kMaxEtagSize = 1 + kMaxHexChars + 1 + kMaxHexChars + 1;

  // Pre-formatted, per-file response header fragments cached alongside the metadata used to invalidate them.
  // Storing the already-formatted bytes lets repeated requests to the same (unchanged) file skip the ETag, date
  // and Content-Type formatting entirely. Field order minimizes padding.
  struct CachedFileHeaders {
    [[nodiscard]] std::string_view contentType() const noexcept { return {pContentType, contentTypeLen}; }
    [[nodiscard]] std::string_view etagView() const noexcept { return {etag, etagLen}; }
    [[nodiscard]] std::string_view lastModifiedView() const noexcept { return {lastModifiedStr, RFC7231DateStrLen}; }

    // Whether 'file' is the file of these headers, and whether it did not change since.
    [[nodiscard]] bool isOf(const File& file) const noexcept;
    [[nodiscard]] bool isUpToDate(const File& file) const noexcept {
      return isOf(file) && fileSize == file.size() && lastModified == file.lastModified();
    }

    const char* pContentType{};                    // stable storage (MIME table / resolver / config default)
    SysTimePoint lastModified{kInvalidTimePoint};  // also the mtime validator; drives conditional comparisons
    std::size_t fileSize{0};                       // size validator
    std::uint32_t contentTypeLen{0};               // length of the MIME type string
    char identity[File::kIdentitySize];       // device and inode of the file, verified to be inside the root directory
    char etag[kMaxEtagSize];                  // formatted strong ETag (quotes included), etagLen bytes used
    char lastModifiedStr[RFC7231DateStrLen];  // formatted RFC 7231 date, valid iff lastModified is valid
    std::uint8_t etagLen{0};                  // 0 means no ETag
    LoadQuery loadQuery{LoadQuery::PageCache};
  };

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Return the async handler answering the requests for which this handler returned nothing: it reads what they need
  // from the disk in the background, then calls a copy of this handler.
  [[nodiscard]] SharedAsyncRequestHandler loadingHandler() const;
#endif

  // Read what the response to 'request' needs from the disk. Called by a background thread.
  void load(const HttpRequestView& request, Loaded& loaded) const;

  // Tell whether this very region of 'file' was loaded recently, for a system that cannot tell.
  [[nodiscard]] bool wasLoaded(const HttpRequestView& request, const File& file, std::size_t offset,
                               std::size_t length) const noexcept;

  // Read a region of the file of 'meta' into 'dst'. Return File::kNotLoaded if it has to be loaded first, only when
  // 'mayLoadFirst'.
  [[nodiscard]] std::size_t readFile(const HttpRequestView& request, const File& file, CachedFileHeaders& meta,
                                     bool mayLoadFirst, std::span<std::byte> dst, std::size_t offset) const;

  // Build a response for the given request, from what was read for it in the background if 'pLoaded' is not null.
  [[nodiscard]] HttpResponse serve(const HttpRequestView& request, Loaded* pLoaded) const;

  // Tell whether the server calls this handler, and can thus call it again: it may then return nothing (an unallocated
  // response) when its file has to be loaded from the disk.
  [[nodiscard]] bool mayBeCalledAgain(const HttpRequestView& request) const noexcept;

  // Tell whether a file reached without link may be served, its path being then its real one: the segments of the
  // request were checked, unlike the name of the index file.
  [[nodiscard]] bool mayHaveNoLink(bool isDirectoryUrl) const;

  // Tell whether the real path of 'path' (symbolic links and Windows short names resolved) may be served: the root
  // directory or below it, without hidden segment below the root unless showHiddenFiles. 'pFile', when not null, is
  // the file opened from 'path': the real path must still designate it, so that a symbolic link retargeted after the
  // opening cannot make the check validate another file. A refusal is logged when 'logRefusal'.
  [[nodiscard]] bool isRealPathServable(const std::filesystem::path& path, const File* pFile,
                                        bool logRefusal = true) const;

  // Format the per-file header fragments (ETag, Last-Modified, Content-Type) for 'file' into 'out'.
  void buildHeaderMeta(std::string_view filePath, const File& file, CachedFileHeaders& out) const;

  // Build the per-file header fragments of a new or changed file: into 'pNode', the cached entry of 'filePath', or into
  // a new one if null (evicting the least-recently-used entry when the cache exceeds its capacity).
  // Returns nullptr when the real path of the file may not be served (see isRealPathServable()): checked once per
  // cached file, and never when 'hasNoLink', its path being then the real one.
  // When caching is disabled, 'scratch' is used as backing storage for the returned value.
  [[nodiscard]] CachedFileHeaders* resolveHeaderMeta(std::string_view filePath, const File& file, CacheNode* pNode,
                                                     bool hasNoLink, CachedFileHeaders& scratch) const;

  // Answer a request whose target could not be opened as a regular file: a directory (see serveDirectory()), a file
  // whose opening failed with 'openError', or something never served. 'targetPath' does not include the name of the
  // index file.
  [[nodiscard]] AERONET_NOINLINE HttpResponse serveWithoutFile(const HttpRequestView& request,
                                                               const std::filesystem::path& targetPath, int openError,
                                                               Loaded* pLoaded) const;

  // Tell whether the directory at 'targetPath' has an index file.
  [[nodiscard]] bool hasIndexFile(const std::filesystem::path& targetPath) const;

  // Serve a directory: its listing, or the redirect to its URL with a trailing slash when requested without it.
  [[nodiscard]] HttpResponse serveDirectory(const HttpRequestView& request, const std::filesystem::path& targetPath,
                                            Loaded* pLoaded) const;

  // Evaluate the preconditions of a request for the file of 'meta'.
  [[nodiscard]] static ConditionalOutcome EvaluateConditionals(const HttpRequestView& request,
                                                               const CachedFileHeaders& meta);

  // Make the response to a request for the file of 'meta' with its validators (ETag, Last-Modified, and Vary on 304):
  // the whole 304 Not Modified or 412 Precondition Failed for such an 'outcome', a 200 without body otherwise.
  [[nodiscard]] HttpResponse makeFileResponse(const HttpRequestView& request, const CachedFileHeaders& meta,
                                              ConditionalOutcome outcome) const;

  // Handle Range / If-Range headers on a GET request, populating 'resp' with a 206 or 416 response when handled.
  // Returns true when 'resp' is complete, or unallocated if the ranges have to be loaded first, only when
  // 'mayLoadFirst'; false falls through to the full 200 response.
  [[nodiscard]] AERONET_NOINLINE bool tryServeRangeRequest(const HttpRequestView& request,
                                                           std::string_view rangeHeaderVal, CachedFileHeaders& meta,
                                                           bool mayLoadFirst, File& file, HttpResponse& resp) const;

  // One cached entry plus its LRU-list linkage. Allocated from a pool that provides pointer-stability across
  // growth, so the map value is a plain CacheNode* and the LRU links are plain CacheNode* too - no index
  // indirection needed. The *map* itself may still relocate elements on erase()/rehash (open addressing), but
  // it only ever stores a pointer to the node, never the node itself, so that relocation never touches this data.
  struct CacheNode {
    CachedFileHeaders headers;
    RawChars32 key;             // needed to erase the map entry when this node is evicted
    CacheNode* pPrev{nullptr};  // neighbor towards the MRU head
    CacheNode* pNext{nullptr};  // neighbor towards the LRU tail
  };

  // Make 'pNode' the most recently used entry.
  void lruTouch(CacheNode* pNode) const {
    lruUnlink(pNode);
    lruPushFront(pNode);
  }
  void lruUnlink(CacheNode* pNode) const;
  void lruPushFront(CacheNode* pNode) const;

  friend class StaticFileHandlerTest;

  std::filesystem::path _root;
  StaticFileConfig _config;

  mutable HashMap<RawChars32, CacheNode*, CityHash, std::equal_to<>> _headerCache;
  mutable ObjectPool<CacheNode> _headerCachePool;
  mutable CacheNode* _lruHead{nullptr};  // most-recently-used
  mutable CacheNode* _lruTail{nullptr};  // least-recently-used (eviction victim)
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  mutable std::shared_ptr<Loader> _pLoader;  // created by the first load, kept by the requests using it
#endif
};

}  // namespace aeronet
