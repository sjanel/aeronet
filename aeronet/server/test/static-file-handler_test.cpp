// Enable syscall overrides for pread in small file inline path (Linux only)
#include "aeronet/base-fd.hpp"
#ifdef AERONET_LINUX
#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#endif

#include <gtest/gtest.h>

#include "aeronet/static-file-handler.hpp"

#ifdef AERONET_POSIX
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef AERONET_LINUX
#include <sys/syscall.h>

#include <cstdarg>
#include <ctime>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"
#include "aeronet/file-sys-test-support.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_LINUX
namespace {
// When not 0, the error of the openat2() system calls: a kernel or a seccomp filter without it.
std::atomic<int> gOpenat2Error{0};
}  // namespace

// Interposes syscall(): libaeronet_sys (File) calls it through the PLT.
extern "C" long syscall(long number, ...) {  // NOLINT(readability-inconsistent-declaration-parameter-name)
  if (const int error = gOpenat2Error.load(); error != 0 && number == SYS_openat2) {
    errno = error;
    return -1;
  }
  va_list args;
  va_start(args, number);
  long params[6];
  for (long& param : params) {
    param = va_arg(args, long);
  }
  va_end(args);
  static const auto realSyscall = aeronet::test::ResolveNext<long (*)(long, ...)>("syscall");
  return realSyscall(number, params[0], params[1], params[2], params[3], params[4], params[5]);
}
#endif

namespace aeronet {

class StaticFileHandlerTest : public ::testing::Test {
 private:
  ConnectionState cs;
  RawChars tmpBuffer;

 protected:
  HttpRequestView req;
  ConcatenatedHeaders globalHeaders;
  CompressionConfig compressionConfig;
  CompressionState compressionState;

  test::ScopedTempDir tmpDir;

  void SetUp() override {
    req._pConnectionInfo = &cs;
    req._pGlobalHeaders = &globalHeaders;
    req._pCompressionState = &compressionState;

    compressionState.pCompressionConfig = &compressionConfig;
  }

  void buildReq(std::string_view filePath) {
    std::string raw;
    raw.append("GET ").append("/").append(filePath).append(" HTTP/1.1\r\nHost: h\r\n\r\n");
    cs.inBuffer.assign(raw);
  }

  void buildReqWithHeaders(std::string_view filePath, std::string_view extraHeaders) {
    std::string raw;
    raw.append("GET ").append("/").append(filePath).append(" HTTP/1.1\r\nHost: h\r\n");
    if (!extraHeaders.empty()) {
      raw.append(extraHeaders).append(http::CRLF);
    }
    raw.append(http::CRLF);
    cs.inBuffer.assign(raw);
  }

  void buildReqWithMethod(std::string_view method, std::string_view filePath, std::string_view extraHeaders = "") {
    std::string raw;
    raw.append(method).append(" ").append("/").append(filePath).append(" HTTP/1.1\r\nHost: h\r\n");
    if (!extraHeaders.empty()) {
      raw.append(extraHeaders).append(http::CRLF);
    }
    raw.append(http::CRLF);
    cs.inBuffer.assign(raw);
  }

  auto setHead(uint32_t maxHeaderBytes = 4096U) {
    HttpRequestView::HeadParseState headParseState = HttpRequestView::HeadParseState::None;  // a new request
    return req.initTrySetHead(cs.inBuffer, headParseState, tmpBuffer, maxHeaderBytes, true, nullptr);
  }

  // The coding negotiated by the request pipeline (which these tests do not run), and addVaryAcceptEncodingHeader.
  void setNegotiatedEncoding(Encoding encoding, bool addVaryAcceptEncoding = true) {
    req._responsePossibleEncoding = encoding;
    req._addVaryAcceptEncoding = addVaryAcceptEncoding;
  }

  // Test-only accessors for the private header cache (the fixture is a friend of StaticFileHandler).
  // The cache is keyed by the resolved absolute file path, so 'name' is resolved against the handler root.
  static std::size_t headerCacheSize(const StaticFileHandler& handler) { return handler._headerCache.size(); }
  static bool headerCacheContains(const StaticFileHandler& handler, std::string_view name) {
    const auto key = (handler._root / name).string();
    return handler._headerCache.contains(std::string_view(key));
  }

  static bool isRealPathServable(const StaticFileHandler& handler, const std::filesystem::path& path,
                                 const File* pFile = nullptr) {
    return handler.isRealPathServable(path, pFile);
  }

  static void writeFileWithSize(const std::filesystem::path& path, std::size_t size, char fill = 'x') {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    std::string chunk(1024, fill);
    std::size_t remaining = size;
    while (remaining > 0) {
      const auto writeLen = std::min<std::size_t>(remaining, chunk.size());
      ofs.write(chunk.data(), static_cast<std::streamsize>(writeLen));
      remaining -= writeLen;
    }
  }
};

TEST(StaticFileHandlerConstructorTest, ThrowsWhenRootMissing) {
  const auto bogusRoot = std::filesystem::path("/tmp/aeronet-no-such-dir");
  EXPECT_THROW({ StaticFileHandler handler(bogusRoot); }, std::invalid_argument);
}

TEST_F(StaticFileHandlerTest, ConstructorFallsBackToAbsoluteOnCanonicalFailure) {
  const auto blocked = tmpDir.dirPath() / "blocked";
  std::filesystem::create_directory(blocked);
  std::filesystem::permissions(blocked, std::filesystem::perms::none, std::filesystem::perm_options::replace);
  EXPECT_NO_THROW({ StaticFileHandler handler(blocked); });
  std::filesystem::permissions(blocked, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
}

TEST_F(StaticFileHandlerTest, Basic) {
  // Create a temp dir and a file inside it

  std::string fileContent = "Hello, static file!";

  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  // Construct handler rooted at the temp directory created by tmpFile
  StaticFileHandler handler(tmpFile.dirPath());

  // Build a raw HTTP GET head buffer and populate HttpRequestView via setHead (friend access)

  buildReq(tmpFile.filename());

  ASSERT_EQ(setHead(), http::StatusCodeOK);

  // Call handler directly and inspect the HttpResponse
  HttpResponse resp = handler(req);

  EXPECT_EQ(resp.status(), http::StatusCodeOK);

  EXPECT_EQ(resp.headerValueOrEmpty(http::AcceptRanges), "bytes");

  // Small files are inlined into the response body (below sendfileThreshold)
  EXPECT_EQ(resp.file(), nullptr);  // No FilePayload for inlined responses
  EXPECT_EQ(resp.bodySize(), fileContent.size());

  // We expect the handler to set Content-Type (default) and Accept-Ranges
  EXPECT_FALSE(tmpFile.filePath().empty());
}

TEST_F(StaticFileHandlerTest, CopyConstructorShouldNotCopyCache) {
  std::string fileContent = "Hello, static file!";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp1 = handler(req);
  EXPECT_EQ(resp1.status(), http::StatusCodeOK);
  EXPECT_EQ(headerCacheSize(handler), 1U);

  // Copy-construct a new handler; the cache should be empty
  StaticFileHandler copyHandler(handler);  // NOLINT(performance-unnecessary-copy-initialization)
  EXPECT_EQ(headerCacheSize(copyHandler), 0U);

  // The original handler's cache should still have the entry
  EXPECT_EQ(headerCacheSize(handler), 1U);
}

TEST_F(StaticFileHandlerTest, CopyAssignmentShouldNotCopyCache) {
  std::string fileContent = "Hello, static file!";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp1 = handler(req);
  EXPECT_EQ(resp1.status(), http::StatusCodeOK);
  EXPECT_EQ(headerCacheSize(handler), 1U);

  test::ScopedTempDir tmpDir2;
  test::ScopedTempFile tmpFile2(tmpDir2, fileContent);

  // Copy-assign a new handler; the cache should be empty
  StaticFileHandler copyHandler(tmpFile2.dirPath());
  copyHandler = handler;
  EXPECT_EQ(headerCacheSize(copyHandler), 0U);

  // The original handler's cache should still have the entry
  EXPECT_EQ(headerCacheSize(handler), 1U);
}

TEST_F(StaticFileHandlerTest, CopyAssignmentToSelfShouldNotDoAnything) {
  std::string fileContent = "Hello, static file!";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp1 = handler(req);
  EXPECT_EQ(resp1.status(), http::StatusCodeOK);
  EXPECT_EQ(headerCacheSize(handler), 1U);

  // Copy-assign to self; the cache should remain unchanged
  auto& selfHandler = handler;
  selfHandler = handler;
  EXPECT_EQ(headerCacheSize(selfHandler), 1U);
}

TEST_F(StaticFileHandlerTest, HeadRequests) {
  std::string fileContent = "Hello, static file!";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());

  // HEAD request
  buildReqWithMethod("HEAD", tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  // HEAD: small files are inlined, but HEAD response should still report the correct size
  EXPECT_EQ(resp.bodySize(), fileContent.size());
}

TEST_F(StaticFileHandlerTest, HeadRangeIsIgnored) {
  const std::string fileContent = "Hello, static file!";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithMethod("HEAD", tmpFile.filename(), "Range: bytes=0-3");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  const HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).empty());
  EXPECT_EQ(resp.bodySize(), fileContent.size());
}

TEST_F(StaticFileHandlerTest, MethodNotAllowed) {
  std::string fileContent = "x";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithMethod("POST", tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Allow), "GET, HEAD");
}

TEST_F(StaticFileHandlerTest, NotFound) {
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("no-such-file.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
}

TEST_F(StaticFileHandlerTest, DefaultIndexServedWhenDirectoryRequested) {
  const auto dirPath = tmpDir.dirPath() / "pages";
  std::filesystem::create_directories(dirPath);
  const std::string fileContent = "Welcome";
  {
    std::ofstream ofs(dirPath / "index.html");
    ofs << fileContent;
  }

  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("pages/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  // Small files below sendfileThreshold are inlined
  EXPECT_EQ(resp.bodySize(), fileContent.size());
}

// An index "file" that is a directory is not served, nor is a file requested as a directory (with a trailing slash).
TEST_F(StaticFileHandlerTest, IndexAndFileOfTheWrongType) {
  std::filesystem::create_directories(tmpDir.dirPath() / "pages" / "index.html");
  std::ofstream(tmpDir.dirPath() / "file.txt") << "content";
  StaticFileHandler handler(tmpDir.dirPath());

  for (std::string_view path : {"pages/", "file.txt/"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << path;
  }
}

TEST_F(StaticFileHandlerTest, DirectoryIndexDisabledReturnsNotFound) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directory(dirPath);

  StaticFileHandler handler(tmpDir.dirPath());
  for (const std::string_view requested : {"assets/", "assets"}) {
    buildReq(requested);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << requested;
  }
}

TEST_F(StaticFileHandlerTest, RejectsTraversalSegments) {
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("../secret");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
}

TEST_F(StaticFileHandlerTest, IgnoresDotSegments) {
  // Create a file and request it with a dot segment in the path
  const std::string fileContent = "hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());
  // Use a leading "." segment which should be ignored and resolve to the same file
  buildReq(std::string("./") + std::string(tmpFile.filename()));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, HandlesEmptySegments) {
  // Create a file and request it with an empty segment (double slash) in the path
  const std::string fileContent = "world";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileHandler handler(tmpFile.dirPath());
  // Request path contains an empty segment '//' (leading double slash), which should be ignored
  buildReq(std::string("/") + std::string(tmpFile.filename()));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, EmptyRequestPathDefaultsToRoot) {
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("");  // results in "/" request
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
}

TEST_F(StaticFileHandlerTest, DirectoryIndexMissing) {
  // Directory exists but no index file -> NotFound
  const auto dirPath = tmpDir.dirPath() / "subdir";
  std::filesystem::create_directory(dirPath);

  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("subdir/index.html");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
}

TEST_F(StaticFileHandlerTest, DirectoryIndexPresent) {
  const auto dirPath = tmpDir.dirPath() / "subdir";
  std::filesystem::create_directories(dirPath);
  // Create index file in the subdirectory manually; ScopedTempFile creates files
  // directly under the provided ScopedTempDir and does not accept nested paths.
  const auto indexPath = dirPath / "index.html";
  {
    std::ofstream ofs(indexPath);
    ofs << "INDEX";
  }
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("subdir/index.html");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, DirectoryListingEscapesAndFormatsSizes) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);

  writeFileWithSize(dirPath / "a-mix&'name.txt", 1536);
  writeFileWithSize(dirPath / "b-rounding.bin", 10189);
  const auto danglingTarget = dirPath / "does-not-exist.txt";
  const auto danglingLink = dirPath / "c-dangling";
  std::error_code ec;
  std::filesystem::create_symlink(danglingTarget, danglingLink, ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  writeFileWithSize(dirPath / "d-large.bin", 25000);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.showHiddenFiles = true;
  cfg.withDirectoryListingCss("body{color:red;}");
  cfg.withInlineFileThresholdBytes(0);

  for (std::size_t maxEntriesToList = 0U; maxEntriesToList <= 5U; ++maxEntriesToList) {
    cfg.maxEntriesToList = maxEntriesToList;
    StaticFileHandler handler(tmpDir.dirPath(), cfg);

    buildReq("assets/");
    ASSERT_EQ(setHead(), http::StatusCodeOK);

    HttpResponse resp = handler(req);
    ASSERT_EQ(resp.status(), http::StatusCodeOK);

    const std::string_view body = resp.bodyInMemory();
    if (maxEntriesToList < 3U) {
      EXPECT_EQ(resp.headerValueOrEmpty(http::XDirectoryListingTruncated), "1");
      EXPECT_TRUE(body.contains(Format("Listing truncated after {} entries.", maxEntriesToList)));
    } else {
      EXPECT_EQ(resp.headerValueOrEmpty(http::XDirectoryListingTruncated), "0");
      EXPECT_FALSE(body.contains("Listing truncated after"));
    }
    EXPECT_TRUE(body.contains("<td class=\"modified\">-</td>"));
    EXPECT_TRUE(body.contains("body{color:red;}"));
    EXPECT_EQ(body.contains("a-mix&amp;&#39;name.txt"), maxEntriesToList >= 1U);
    EXPECT_EQ(body.contains("1.5 KiB"), maxEntriesToList >= 1U);
    EXPECT_EQ(body.contains("b-rounding.bin"), maxEntriesToList >= 2U);
    EXPECT_EQ(body.contains("10 KiB"), maxEntriesToList >= 2U);
    // A dangling link is answered 404: not listed.
    EXPECT_FALSE(body.contains("c-dangling"));
    EXPECT_EQ(body.contains("d-large.bin"), maxEntriesToList >= 3U);
    EXPECT_EQ(body.contains("24 KiB"), maxEntriesToList >= 3U);
  }
}

TEST_F(StaticFileHandlerTest, DirectoryListingEscapesAngleBracketsAndQuote) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);

  writeFileWithSize(dirPath / "a<angle>.txt", 1);
  writeFileWithSize(dirPath / "b\"quote.txt", 1);

  // <, >, and " are forbidden filename characters on Windows; skip if creation failed
  std::error_code ec;
  if (!std::filesystem::exists(dirPath / "a<angle>.txt", ec) || ec) {
    GTEST_SKIP() << "Filenames with <, >, \" are not supported on this platform";
  }

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodeOK);

  const std::string_view body = resp.bodyInMemory();
  EXPECT_TRUE(body.contains("a&lt;angle&gt;.txt"));
  EXPECT_TRUE(body.contains("b&quot;quote.txt"));
}

TEST_F(StaticFileHandlerTest, DirectoryListingFormatsLargeSizesWithoutDecimals) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);
  writeFileWithSize(dirPath / "large.bin", 25000);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodeOK);
  const std::string_view body = resp.bodyInMemory();
  EXPECT_TRUE(body.contains("24 KiB"));
  EXPECT_EQ(resp.headerValueOrEmpty(http::XDirectoryListingTruncated), "0");

  cfg.enableDirectoryIndex = false;
  StaticFileHandler handlerNoIndex(tmpDir.dirPath(), cfg);
  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handlerNoIndex(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
}

TEST_F(StaticFileHandlerTest, DirectoryListingUsesCustomRenderer) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);
  writeFileWithSize(dirPath / "alpha.txt", 4);
  writeFileWithSize(dirPath / "beta.txt", 8);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  bool rendererCalled = false;
  cfg.directoryIndexRenderer = [&rendererCalled](const std::filesystem::path& directory,
                                                 std::span<const std::filesystem::directory_entry> entries) {
    rendererCalled = true;
    EXPECT_FALSE(entries.empty());
    EXPECT_TRUE(std::filesystem::exists(directory));
    return std::string{"<html>custom</html>"};
  };
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  ASSERT_TRUE(rendererCalled);
  EXPECT_EQ(resp.bodyInMemory(), "<html>custom</html>");
  EXPECT_EQ(resp.headerValueOrEmpty(http::XDirectoryListingTruncated), "0");
}

TEST_F(StaticFileHandlerTest, DirectoryListingFormatsOneMegabyteWithDecimal) {
  const auto dirPath = tmpDir.dirPath() / "megadir";
  std::filesystem::create_directories(dirPath);

  // Create a 1 MiB file to exercise MB formatting (1.0 MB)
  const std::size_t oneMiB = 1024UL * 1024U;
  writeFileWithSize(dirPath / "big.bin", oneMiB);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("megadir/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodeOK);
  const std::string_view body = resp.bodyInMemory();

  // The listing should contain the size formatted as "1.0 MiB"
  EXPECT_TRUE(body.contains("1.0 MiB"));
}

#ifdef AERONET_POSIX
TEST_F(StaticFileHandlerTest, DirectoryListingFailsWhenDirectoryUnreadable) {
  const auto dirPath = tmpDir.dirPath() / "sealed";
  std::filesystem::create_directory(dirPath);

  if (geteuid() == 0) {
    GTEST_SKIP() << "Running as root; unreadable-directory semantics unreliable in containers";
  }

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("sealed/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);

  std::filesystem::permissions(dirPath, std::filesystem::perms::none, std::filesystem::perm_options::replace);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeInternalServerError);
  std::filesystem::permissions(dirPath, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
}

// Entries whose metadata cannot be read are still listed, without size or date: a FIFO (no size), and the entries of a
// directory that can be read but not searched (no status at all).
TEST_F(StaticFileHandlerTest, DirectoryListingOfEntriesWithoutMetadata) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "Running as root: permissions are not enforced";
  }
  const auto dirPath = tmpDir.dirPath() / "special";
  std::filesystem::create_directory(dirPath);
  ASSERT_EQ(::mkfifo((dirPath / "a-fifo").c_str(), 0600), 0);
  writeFileWithSize(dirPath / "b-file.bin", 1536);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("special/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_TRUE(resp.bodyInMemory().contains(R"(<a href="a-fifo">a-fifo</a></td><td class="size">-</td>)"))
      << resp.bodyInMemory();
  EXPECT_TRUE(resp.bodyInMemory().contains("1.5 KiB"));

  // Readable, not searchable: the names are listed, without metadata.
  std::filesystem::permissions(dirPath, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace);
  buildReq("special/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  std::filesystem::permissions(dirPath, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  ASSERT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_TRUE(resp.bodyInMemory().contains("b-file.bin"));
  EXPECT_FALSE(resp.bodyInMemory().contains("1.5 KiB"));
}
#endif

TEST_F(StaticFileHandlerTest, DirectoryListingEnabled) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);
  std::uniform_int_distribution<> dist(0, 1);
  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937 rng(12345);

  vector<std::string> elements;

  for (char ch = 'a'; ch <= 'z'; ++ch) {
    // take a uniformly random boolean to decide whether to create file or directory
    std::string name(1, ch);
    if (dist(rng) == 0) {
      name += ".txt";
      std::ofstream(dirPath / name) << ch;
    } else {
      name += ".dir";
      std::filesystem::create_directory(dirPath / name);
    }
    elements.emplace_back(std::move(name));
  }

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.headerValueOrEmpty(http::CacheControl), "no-cache");
  const std::string_view body = resp.bodyInMemory();
  EXPECT_TRUE(body.contains("Index of /assets/"));
  for (const auto& elem : elements) {
    EXPECT_TRUE(body.contains(elem));
    if (elem.ends_with(".dir")) {
      EXPECT_TRUE(body.contains("href=\"" + elem + "/\""));
    }
  }
}

TEST_F(StaticFileHandlerTest, DirectoryListingRedirectsWithoutSlash) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directory(dirPath);

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));

  buildReq("assets");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  EXPECT_EQ(resp.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), "/assets/");
}

// The request path is percent-decoded: the Location re-encodes it, the name of a directory being able to hold bytes
// that would make it another URI ('?', '%', ' '), or inject header lines (CR, LF, forbidden in Windows file names).
TEST_F(StaticFileHandlerTest, DirectoryRedirectLocationIsReEncoded) {
  struct Case {
    std::string_view dirName;
    std::string_view encodedName;
  };
  static constexpr Case kCases[]{
      {"a b%c", "a%20b%25c"},
#ifndef AERONET_WINDOWS
      {"q?x\r\nset-cookie: y=1", "q%3Fx%0D%0Aset-cookie:%20y=1"},
#endif
  };
  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));

  for (const auto& [dirName, encodedName] : kCases) {
    SCOPED_TRACE(encodedName);
    std::filesystem::create_directory(tmpDir.dirPath() / dirName);
    buildReq(encodedName);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);

    EXPECT_EQ(resp.status(), http::StatusCodeMovedPermanently);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Location), Format("/{}/", encodedName));
    EXPECT_FALSE(resp.hasHeader("set-cookie"));
    EXPECT_EQ(resp.headerValueOrEmpty(http::CacheControl), "no-cache");
  }
}

// Empty segments are skipped when resolving the path: "//assets" is the directory "assets", whose redirect keeps the
// path but must not start with "//", which a client takes for another host (RFC 3986 §4.2).
TEST_F(StaticFileHandlerTest, DirectoryRedirectLocationIsNotANetworkPathReference) {
  std::filesystem::create_directory(tmpDir.dirPath() / "assets");

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));

  buildReq("/assets");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  EXPECT_EQ(resp.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), "/.//assets/");
}

TEST_F(StaticFileHandlerTest, DirectoryListingHonorsHiddenFilesFlag) {
  const auto dirPath = tmpDir.dirPath() / "assets";
  std::filesystem::create_directories(dirPath);
  std::ofstream(dirPath / ".secret") << "hidden";
  std::ofstream(dirPath / "visible.txt") << "content";

  StaticFileConfig cfgNoHidden;
  cfgNoHidden.enableDirectoryIndex = true;
  cfgNoHidden.withDefaultIndex("");
  StaticFileHandler handlerNoHidden(tmpDir.dirPath(), cfgNoHidden);

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse respHidden = handlerNoHidden(req);
  const std::string_view bodyHidden = respHidden.bodyInMemory();
  EXPECT_EQ(respHidden.status(), http::StatusCodeOK);
  EXPECT_FALSE(bodyHidden.contains(".secret"));
  EXPECT_TRUE(bodyHidden.contains("visible.txt"));

  StaticFileConfig cfgShowHidden;
  cfgShowHidden.enableDirectoryIndex = true;
  cfgShowHidden.showHiddenFiles = true;
  cfgShowHidden.withDefaultIndex("");
  StaticFileHandler handlerShowHidden(tmpDir.dirPath(), cfgShowHidden);

  buildReq("assets/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse respShow = handlerShowHidden(req);
  const std::string_view bodyShow = respShow.bodyInMemory();
  EXPECT_EQ(respShow.status(), http::StatusCodeOK);
  EXPECT_TRUE(bodyShow.contains(".secret"));
}

TEST_F(StaticFileHandlerTest, HiddenFilesAreNotServedByDefault) {
  std::filesystem::create_directories(tmpDir.dirPath() / ".git");
  std::filesystem::create_directories(tmpDir.dirPath() / "assets" / ".cache");
  std::ofstream(tmpDir.dirPath() / ".env") << "SECRET=1";
  std::ofstream(tmpDir.dirPath() / ".git" / "config") << "[core]";
  std::ofstream(tmpDir.dirPath() / "assets" / ".cache" / "data") << "cached";
  std::ofstream(tmpDir.dirPath() / "assets" / ".htpasswd") << "user:hash";

  StaticFileHandler handler(tmpDir.dirPath());
  for (std::string_view path : {".env", ".git/config", "assets/.cache/data", "assets/.htpasswd", "./.env"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeNotFound) << path;
  }

  StaticFileConfig cfg;
  cfg.showHiddenFiles = true;
  StaticFileHandler handlerShowHidden(tmpDir.dirPath(), cfg);
  for (std::string_view path : {".env", ".git/config", "assets/.cache/data", "assets/.htpasswd"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handlerShowHidden(req);
    EXPECT_EQ(resp.status(), http::StatusCodeOK) << path;
  }
}

TEST_F(StaticFileHandlerTest, WellKnownDirectoryIsServedAndListed) {
  const auto wellKnown = tmpDir.dirPath() / ".well-known";
  std::filesystem::create_directories(wellKnown / "acme-challenge");
  std::ofstream(wellKnown / "security.txt") << "Contact: mailto:security@example.com";
  std::ofstream(wellKnown / "acme-challenge" / "token") << "token.thumbprint";
  std::ofstream(wellKnown / ".hidden") << "hidden";

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);
  for (std::string_view path : {".well-known/security.txt", ".well-known/acme-challenge/token"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeOK) << path;
  }

  // Dotfiles inside '.well-known' stay hidden.
  buildReq(".well-known/.hidden");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound);

  buildReq("");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse listing = handler(req);
  ASSERT_EQ(listing.status(), http::StatusCodeOK);
  EXPECT_TRUE(listing.bodyInMemory().contains(".well-known"));

  buildReq(".well-known/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse wellKnownListing = handler(req);
  ASSERT_EQ(wellKnownListing.status(), http::StatusCodeOK);
  EXPECT_TRUE(wellKnownListing.bodyInMemory().contains("security.txt"));
  EXPECT_FALSE(wellKnownListing.bodyInMemory().contains(".hidden"));
}

#ifdef AERONET_POSIX
// A file name may hold a line break on POSIX: its log stays on one line.
TEST_F(StaticFileHandlerTest, RefusedPathIsLoggedEscaped) {
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directories(root);
  std::ofstream(tmpDir.dirPath() / "secret.txt") << "secret";
  std::filesystem::create_symlink(tmpDir.dirPath() / "secret.txt", root / "a\nforged");
  StaticFileHandler handler(root);

  buildReq("a%0Aforged");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const test::ScopedLogLevel level(log::level::warn);
  std::string logs;
  {
    test::LogCapture capture;
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound);
    logs = capture.take();
  }
  EXPECT_TRUE(logs.contains(R"(/a\nforged': it resolves outside of the root directory)")) << logs;
  EXPECT_FALSE(logs.contains("\nforged")) << logs;
}
#endif

TEST_F(StaticFileHandlerTest, SymlinksAreOnlyFollowedInsideRoot) {
  const auto root = tmpDir.dirPath() / "root";
  const auto outside = tmpDir.dirPath() / "outside";
  std::filesystem::create_directories(root / "real");
  std::filesystem::create_directories(outside / "dir");
  std::ofstream(root / "real" / "inside.txt") << "inside";
  std::ofstream(outside / "secret.txt") << "secret";
  std::ofstream(outside / "dir" / "file.txt") << "outside dir file";
  // A sibling whose name starts with the root name must not be considered inside it.
  std::filesystem::create_directories(tmpDir.dirPath() / "root2");
  std::ofstream(tmpDir.dirPath() / "root2" / "sibling.txt") << "sibling";

  std::error_code ec;
  std::filesystem::create_symlink(root / "real" / "inside.txt", root / "link-inside.txt", ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  std::filesystem::create_directory_symlink(root / "real", root / "link-dir-inside");
  std::filesystem::create_symlink(outside / "secret.txt", root / "link-outside.txt");
  std::filesystem::create_directory_symlink(outside / "dir", root / "link-dir-outside");
  std::filesystem::create_symlink(tmpDir.dirPath() / "root2" / "sibling.txt", root / "link-sibling.txt");

  for (std::size_t headerCacheCapacity : {std::size_t{0}, std::size_t{16}}) {
    StaticFileConfig cfg;
    cfg.enableDirectoryIndex = true;
    cfg.withDefaultIndex("");
    cfg.withHeaderCacheCapacity(headerCacheCapacity);
    StaticFileHandler handler(root, cfg);

    // Twice, to exercise the header cache.
    for (int round = 0; round < 2; ++round) {
      for (std::string_view path : {"link-inside.txt", "link-dir-inside/inside.txt", "real/inside.txt"}) {
        buildReq(path);
        ASSERT_EQ(setHead(), http::StatusCodeOK);
        HttpResponse resp = handler(req);
        EXPECT_EQ(resp.status(), http::StatusCodeOK) << path;
        EXPECT_EQ(resp.bodyInMemory(), "inside") << path;
      }
      for (std::string_view path :
           {"link-outside.txt", "link-dir-outside/file.txt", "link-dir-outside/", "link-sibling.txt"}) {
        buildReq(path);
        ASSERT_EQ(setHead(), http::StatusCodeOK);
        EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << path;
      }
    }

    buildReq("link-dir-inside/");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse listing = handler(req);
    EXPECT_EQ(listing.status(), http::StatusCodeOK);
    EXPECT_TRUE(listing.bodyInMemory().contains("inside.txt"));

    // A link to a directory is a directory: redirected to the canonical form with a trailing slash.
    buildReq("link-dir-inside");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse redirect = handler(req);
    EXPECT_EQ(redirect.status(), http::StatusCodeMovedPermanently);
    EXPECT_EQ(redirect.headerValueOrEmpty(http::Location), "/link-dir-inside/");
  }
}

TEST_F(StaticFileHandlerTest, IsRealPathServable) {
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directories(root / "sub");
  std::filesystem::create_directories(root / ".git");
  std::filesystem::create_directories(root / ".well-known");
  std::filesystem::create_directories(tmpDir.dirPath() / "root-sibling");
  std::ofstream(root / "sub" / "a.txt") << "a";
  std::ofstream(root / "sub" / "b.txt") << "b";
  StaticFileHandler handler(root);
  EXPECT_TRUE(isRealPathServable(handler, root));
  EXPECT_TRUE(isRealPathServable(handler, root / "sub"));
  EXPECT_TRUE(isRealPathServable(handler, root / "sub" / ".."));
  EXPECT_TRUE(isRealPathServable(handler, root / ".well-known"));
  EXPECT_FALSE(isRealPathServable(handler, tmpDir.dirPath()));
  EXPECT_FALSE(isRealPathServable(handler, tmpDir.dirPath() / "root-sibling"));
  EXPECT_FALSE(isRealPathServable(handler, root / ".."));
  // A path that cannot be resolved is never considered inside the root.
  EXPECT_FALSE(isRealPathServable(handler, root / "missing"));
  EXPECT_FALSE(isRealPathServable(handler, root / ".git"));
  EXPECT_FALSE(isRealPathServable(handler, root / "sub" / ".." / ".git"));

  StaticFileConfig cfg;
  cfg.showHiddenFiles = true;
  StaticFileHandler handlerShowHidden(root, cfg);
  EXPECT_TRUE(isRealPathServable(handlerShowHidden, root / ".git"));

  // The opened file must be the one designated by the real path.
  const File fileA((root / "sub" / "a.txt").string());
  ASSERT_TRUE(static_cast<bool>(fileA));
  EXPECT_TRUE(isRealPathServable(handler, root / "sub" / "a.txt", &fileA));
  EXPECT_FALSE(isRealPathServable(handler, root / "sub" / "b.txt", &fileA));
}

TEST_F(StaticFileHandlerTest, RootMayBeHidden) {
  // Only the path below the root is checked for hidden segments.
  const auto root = tmpDir.dirPath() / ".site";
  std::filesystem::create_directories(root / "assets");
  std::ofstream(root / "assets" / "app.js") << "app";

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  cfg.withDefaultIndex("");
  StaticFileHandler handler(root, cfg);
  for (std::string_view path : {"assets/app.js", "assets/", ""}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeOK) << path;
  }
}

TEST_F(StaticFileHandlerTest, LinksToHiddenFilesAreNotServed) {
  // The request shows no hidden segment, but the real path does: the hidden rule applies to it as well (this is also
  // how a Windows short name, such as GIT~1 for .git, is caught).
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directories(root / ".git");
  std::filesystem::create_directories(root / ".well-known");
  std::ofstream(root / ".env") << "SECRET=1";
  std::ofstream(root / ".git" / "config") << "[core]";
  std::ofstream(root / ".well-known" / "security.txt") << "Contact: mailto:security@example.com";

  std::error_code ec;
  std::filesystem::create_symlink(root / ".env", root / "env.txt", ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  std::filesystem::create_directory_symlink(root / ".git", root / "git");
  std::filesystem::create_symlink(root / ".well-known" / "security.txt", root / "security.txt");

  for (std::size_t headerCacheCapacity : {std::size_t{0}, std::size_t{16}}) {
    StaticFileConfig cfg;
    cfg.enableDirectoryIndex = true;
    cfg.withDefaultIndex("");
    cfg.withHeaderCacheCapacity(headerCacheCapacity);
    StaticFileHandler handler(root, cfg);
    for (std::string_view path : {"env.txt", "git/config", "git/"}) {
      buildReq(path);
      ASSERT_EQ(setHead(), http::StatusCodeOK);
      EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << path;
    }
    buildReq("security.txt");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeOK);

    cfg.showHiddenFiles = true;
    StaticFileHandler handlerShowHidden(root, cfg);
    for (std::string_view path : {"env.txt", "git/config", "git/"}) {
      buildReq(path);
      ASSERT_EQ(setHead(), http::StatusCodeOK);
      EXPECT_EQ(handlerShowHidden(req).status(), http::StatusCodeOK) << path;
    }
  }
}

TEST_F(StaticFileHandlerTest, LinkSwappedWhileServingNeverServesOutsideFile) {
  // A link flipped between a file inside the root and a file outside of it: a request may open the outside file, then
  // resolve the path of the inside one. The opened file must then be refused, as it is not the checked one.
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directories(root);
  const auto inside = root / "inside.txt";
  const auto outside = tmpDir.dirPath() / "outside.txt";
  std::ofstream(inside) << "inside";
  std::ofstream(outside) << "secret";

  const auto link = root / "link.txt";
  std::error_code ec;
  std::filesystem::create_symlink(inside, link, ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }

  std::atomic<bool> stop{false};
  std::thread flipper([&] {
    // Replaced atomically (rename), so that the link always exists.
    const auto tmpLink = tmpDir.dirPath() / "link.tmp";
    bool toOutside = true;
    while (!stop.load(std::memory_order_relaxed)) {
      std::error_code flipEc;
      std::filesystem::remove(tmpLink, flipEc);
      std::filesystem::create_symlink(toOutside ? outside : inside, tmpLink, flipEc);
      std::filesystem::rename(tmpLink, link, flipEc);
      toOutside = !toOutside;
    }
  });

  StaticFileConfig cfg;
  cfg.withHeaderCacheCapacity(0);  // every request checks the real path
  StaticFileHandler handler(root, cfg);
  for (int iteration = 0; iteration < 2000; ++iteration) {
    buildReq("link.txt");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    if (resp.status() == http::StatusCodeOK) {
      EXPECT_EQ(resp.bodyInMemory(), "inside");
    } else {
      // Refused: not found when the real path check rejects it, or unavailable when open() itself fails on the link
      // being renamed over (macOS returns EINVAL in that race, Linux never fails it).
      EXPECT_TRUE(resp.status() == http::StatusCodeNotFound || resp.status() == http::StatusCodeServiceUnavailable)
          << resp.status();
    }
  }
  stop.store(true, std::memory_order_relaxed);
  flipper.join();
}

TEST_F(StaticFileHandlerTest, DanglingSymlinkIsNotFound) {
  std::error_code ec;
  std::filesystem::create_symlink(tmpDir.dirPath() / "does-not-exist.txt", tmpDir.dirPath() / "dangling.txt", ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("dangling.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound);
}

#ifdef AERONET_POSIX
TEST_F(StaticFileHandlerTest, SpecialFilesAreNotServed) {
  // Opening a FIFO for reading blocks until a writer shows up: it must never be opened.
  const auto fifoPath = tmpDir.dirPath() / "fifo";
  ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0) << std::strerror(errno);
  StaticFileHandler handler(tmpDir.dirPath());
  buildReq("fifo");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound);
}
#endif

TEST_F(StaticFileHandlerTest, RetargetedSymlinkIsCheckedAgain) {
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directories(root);
  // Same size and modification time inside and outside: only the file identity tells them apart.
  std::ofstream(root / "inside.txt") << "content";
  std::ofstream(tmpDir.dirPath() / "outside.txt") << "content";
  std::filesystem::last_write_time(tmpDir.dirPath() / "outside.txt",
                                   std::filesystem::last_write_time(root / "inside.txt"));

  const auto link = root / "link.txt";
  std::error_code ec;
  std::filesystem::create_symlink(root / "inside.txt", link, ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }

  StaticFileHandler handler(root);
  buildReq("link.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
  EXPECT_TRUE(headerCacheContains(handler, "link.txt"));

  std::filesystem::remove(link);
  std::filesystem::create_symlink(tmpDir.dirPath() / "outside.txt", link);

  buildReq("link.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound);

  // Pointing back inside the root serves the file again.
  std::filesystem::remove(link);
  std::filesystem::create_symlink(root / "inside.txt", link);
  buildReq("link.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, RootWithTrailingSeparatorServesFilesAndListing) {
  std::ofstream(tmpDir.dirPath() / "file.txt") << "content";

  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath() / "", cfg);

  buildReq("file.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);

  buildReq("");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, RangeHeaderForms) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  struct Case {
    std::string_view rangeHeader;
    http::StatusCode status;
    std::string_view contentRange;  // empty: no Content-Range
    std::string_view body;          // empty: not checked
  };
  static constexpr std::string_view kWholeFile = "0123456789";
  static constexpr std::string_view kInvalid = "Invalid Range\n";
  static constexpr Case kCases[]{
      {"Range: bytes=, 2-5,,", http::StatusCodePartialContent, "bytes 2-5/10", ""},  // empty list elements are ignored
      {"Range: BYTES=2-5", http::StatusCodePartialContent, "bytes 2-5/10", ""},  // the range unit is case-insensitive
      {
          "Range: bytes= 2-5",
          http::StatusCodePartialContent,
          "bytes 2-5/10",
          "",
      },  // OWS after "=" (RFC 9110 errata 7419)
      {"Range: bytes=-3", http::StatusCodePartialContent, "bytes 7-9/10", ""},
      {"Range: bytes=3-", http::StatusCodePartialContent, "bytes 3-9/10", ""},
      {"Range: bytes=100-200", http::StatusCodeRangeNotSatisfiable, "bytes */10", ""},
      {"Range: bytes=10-", http::StatusCodeRangeNotSatisfiable, "bytes */10", "Range Not Satisfiable\n"},
      // No OWS is permitted inside an int-range, between first-pos, "-" and last-pos.
      {"Range: bytes=2 -5", http::StatusCodeRangeNotSatisfiable, "bytes */10", kInvalid},
      {"Range: bytes=2- 5", http::StatusCodeRangeNotSatisfiable, "bytes */10", kInvalid},
      {"Range: bytes=8-4", http::StatusCodeRangeNotSatisfiable, "bytes */10", kInvalid},  // end before start
      // Ignored: the whole file is served.
      {"Range: items=2-5", http::StatusCodeOK, "", kWholeFile},
      {"Range: ", http::StatusCodeOK, "", ""},
      {"Range: bytes=,,,", http::StatusCodeOK, "", kWholeFile},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.rangeHeader);
    buildReqWithHeaders(tmpFile.filename(), tc.rangeHeader);
    ASSERT_EQ(setHead(), http::StatusCodeOK);

    const HttpResponse resp = handler(req);

    EXPECT_EQ(resp.status(), tc.status);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), tc.contentRange);
    if (!tc.body.empty()) {
      EXPECT_EQ(resp.bodyInMemory(), tc.body);
    }
  }
}

TEST_F(StaticFileHandlerTest, RangeInvalidFormsReturnErrors) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  struct Case {
    const char* header;
    const char* expectedBody;
  };
  static constexpr Case cases[]{
      {"Range: bytes=", "Invalid Range\n"},           {"Range: bytes=5", "Invalid Range\n"},
      {"Range: bytes=5-a", "Invalid Range\n"},        {"Range: bytes=5-6a", "Invalid Range\n"},
      {"Range: bytes= - \t", "Invalid Range\n"},      {"Range: bytes=15-1", "Invalid Range\n"},
      {"Range: bytes=-0", "Range Not Satisfiable\n"},
  };

  for (const auto& testCase : cases) {
    buildReqWithHeaders(tmpFile.filename(), testCase.header);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable) << testCase.header;
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), "bytes */10") << testCase.header;
    EXPECT_EQ(resp.bodyInMemory(), testCase.expectedBody) << testCase.header;
  }
}

// RFC 9110 §14.1.2: an int-range of an empty representation is unsatisfiable, a non-zero suffix-range is satisfiable
// (the whole, empty, representation): no Content-Range can describe it, the Range is ignored (§14.2) and the empty file
// is answered 200, not 416.
TEST_F(StaticFileHandlerTest, RangeRequestsOnEmptyFile) {
  const auto filePath1 = tmpDir.dirPath() / "empty.bin";
  {
    std::ofstream ofs(filePath1);
  }

  StaticFileHandler handler(tmpDir.dirPath());

  for (std::string_view range : {"Range: bytes=0-", "Range: bytes=-0", "Range: bytes=0-0, 5-"}) {
    SCOPED_TRACE(range);
    buildReqWithHeaders(filePath1.filename().string(), range);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), "bytes */0");
    EXPECT_EQ(resp.bodyInMemory(), "Range Not Satisfiable\n");
  }

  for (std::string_view range : {"Range: bytes=-1", "Range: bytes=0-, -5"}) {
    SCOPED_TRACE(range);
    buildReqWithHeaders(filePath1.filename().string(), range);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).empty());
    EXPECT_EQ(resp.bodySize(), 0U);
  }

  // A syntax error still makes the whole Range invalid.
  buildReqWithHeaders(filePath1.filename().string(), "Range: bytes=-1, x");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeRangeNotSatisfiable);
}

TEST_F(StaticFileHandlerTest, IfRangeHonorsEtagsAndDates) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;

  static constexpr bool kBools[]{true, false};
  for (bool enableConditionals : kBools) {
    cfg.enableConditional = enableConditionals;
    for (bool addLastModified : kBools) {
      cfg.addLastModified = addLastModified;
      for (bool enableEtag : kBools) {
        cfg.addEtag = enableEtag;
        for (bool enableDirectoryIndex : kBools) {
          cfg.enableDirectoryIndex = enableDirectoryIndex;
          for (bool enableRange : kBools) {
            cfg.enableRange = enableRange;
            StaticFileHandler handler(tmpDir.dirPath(), cfg);

            buildReq(tmpFile.filename());
            ASSERT_EQ(setHead(), http::StatusCodeOK);
            HttpResponse baseResp = handler(req);
            const std::string etag(baseResp.headerValueOrEmpty(http::ETag));
            const std::string lastModified(baseResp.headerValueOrEmpty(http::LastModified));
            ASSERT_EQ(etag.empty(), !enableEtag);
            ASSERT_EQ(lastModified.empty(), !addLastModified);
            const std::string futureDate = "Thu, 31 Dec 2099 23:59:59 GMT";

            auto makeRangeHeaders = [&](std::string_view rangeHeader, std::string_view ifRangeHeader) {
              std::string headers(rangeHeader);
              if (!ifRangeHeader.empty()) {
                headers.append("\r\nIf-Range: ").append(ifRangeHeader);
              }
              return headers;
            };

            // Recompute the internal last-modified and strong ETag the same way the handler does
            // so we can evaluate If-Range using the same rules.
            std::error_code lastWriteEc;
            SysTimePoint internalLastModified = kInvalidTimePoint;
            if (addLastModified || enableConditionals || enableEtag) {
              const auto wt = std::filesystem::last_write_time(tmpFile.filePath(), lastWriteEc);
              if (!lastWriteEc) {
                internalLastModified = std::chrono::clock_cast<SysClock>(wt);
              }
            }

            auto makeHex = [](unsigned long long val) {
              std::ostringstream ss;
              ss << std::hex << std::nouppercase << val;
              return ss.str();
            };

            const unsigned long long fileSizeULL = static_cast<unsigned long long>(tmpFile.content().size());
            std::string internalEtag;
            if ((enableEtag || enableConditionals) && internalLastModified != kInvalidTimePoint) {
              const auto nanos =
                  std::chrono::duration_cast<std::chrono::nanoseconds>(internalLastModified.time_since_epoch()).count();
              internalEtag = '"' + makeHex(fileSizeULL) + '-' + makeHex(static_cast<unsigned long long>(nanos)) + '"';
            }

            // For each If-Range variant compare the handler's response with and without If-Range.
            // Server semantics: If If-Range matches, the range handling should be the same as the
            // Range-only response. Otherwise the server should return the full entity (200).
            auto checkIfRangeBehavior = [&](const std::string& ifRangeVal) {
              buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-1");
              ASSERT_EQ(setHead(), http::StatusCodeOK);
              HttpResponse rangeOnlyResp = handler(req);

              const std::string hdrs = makeRangeHeaders("Range: bytes=0-1", ifRangeVal);
              buildReqWithHeaders(tmpFile.filename(), hdrs);
              ASSERT_EQ(setHead(), http::StatusCodeOK);
              HttpResponse withIfRangeResp = handler(req);

              // Either the If-Range was honored -> same as Range-only, or it wasn't -> full body (200)
              const bool honored = withIfRangeResp.status() == rangeOnlyResp.status();
              const bool notHonored = withIfRangeResp.status() == http::StatusCodeOK;
              EXPECT_TRUE(honored || notHonored) << "If-Range did neither honor range nor return full body: " << hdrs;
            };

            checkIfRangeBehavior(etag);
            checkIfRangeBehavior(etag + "-mismatch");
            checkIfRangeBehavior("W/\"weak\"");
            checkIfRangeBehavior("   ");
            checkIfRangeBehavior(futureDate);
            checkIfRangeBehavior("Sat, 01 Jan 2000 00:00:00 GMT");
            checkIfRangeBehavior("INVALID");
          }
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Multipart / multi-range tests (RFC 9110 multipart/byteranges)
// ---------------------------------------------------------------------------
namespace {
// Helper: parse a multipart/byteranges response body into parts.
struct MultipartPart {
  std::string contentType;
  std::string contentRange;
  std::string body;
};

vector<MultipartPart> ParseMultipartByteranges(std::string_view contentTypeHeader, std::string_view body) {
  // Extract boundary from "multipart/byteranges; boundary=XYZ"
  auto bpos = contentTypeHeader.find("boundary=");
  if (bpos == std::string_view::npos) {
    return {};
  }
  std::string boundary(contentTypeHeader.substr(bpos + 9));

  std::string delimiter = "\r\n--" + boundary;

  vector<MultipartPart> parts;
  std::string_view remaining = body;

  // Body starts with \r\n--boundary (first delimiter)
  auto firstDelim = remaining.find(delimiter);
  if (firstDelim == std::string_view::npos) {
    return {};
  }
  remaining.remove_prefix(firstDelim + delimiter.size());

  while (true) {
    // Check for closing boundary
    if (remaining.starts_with("--")) {
      break;
    }
    // Expect \r\n after delimiter
    if (!remaining.starts_with(http::CRLF)) {
      break;
    }
    remaining.remove_prefix(http::CRLF.size());

    // Find end of headers (blank line)
    auto headerEnd = remaining.find(http::DoubleCRLF);
    if (headerEnd == std::string_view::npos) {
      break;
    }
    auto headerBlock = remaining.substr(0, headerEnd);
    remaining.remove_prefix(headerEnd + http::DoubleCRLF.size());

    MultipartPart part;
    // Parse headers
    while (!headerBlock.empty()) {
      auto lineEnd = headerBlock.find(http::CRLF);
      auto line = (lineEnd == std::string_view::npos) ? headerBlock : headerBlock.substr(0, lineEnd);
      auto colon = line.find(':');
      if (colon != std::string_view::npos) {
        auto key = line.substr(0, colon);
        auto val = line.substr(colon + 1);
        while (!val.empty() && val.front() == ' ') {
          val.remove_prefix(1);
        }
        if (key == "Content-Type") {
          part.contentType = std::string(val);
        } else if (key == "Content-Range") {
          part.contentRange = std::string(val);
        }
      }
      if (lineEnd == std::string_view::npos) {
        break;
      }
      headerBlock.remove_prefix(lineEnd + http::CRLF.size());
    }

    // Find next delimiter
    auto nextDelim = remaining.find(delimiter);
    if (nextDelim == std::string_view::npos) {
      break;
    }
    part.body = std::string(remaining.substr(0, nextDelim));
    remaining.remove_prefix(nextDelim + delimiter.size());
    parts.push_back(std::move(part));
  }

  return parts;
}
}  // namespace

TEST_F(StaticFileHandlerTest, MultiRangeResponseReturns206) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
}

TEST_F(StaticFileHandlerTest, MultiRangeResponseContentType) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
  auto ct = resp.headerValueOrEmpty(http::ContentType);
  EXPECT_TRUE(ct.starts_with("multipart/byteranges; boundary=")) << "Got: " << ct;
}

TEST_F(StaticFileHandlerTest, MultiRangeResponseBodyIsParseable) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto ct = resp.headerValueOrEmpty(http::ContentType);
  auto body = resp.bodyInMemory();
  auto parts = ParseMultipartByteranges(ct, body);
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "0123");
  EXPECT_EQ(parts[1].body, "5678");
}

TEST_F(StaticFileHandlerTest, MultiRangePerPartContentRange) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].contentRange, "bytes 0-3/10");
  EXPECT_EQ(parts[1].contentRange, "bytes 5-8/10");
}

TEST_F(StaticFileHandlerTest, MultiRangePerPartContentType) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  // Both parts should have the file's content type
  EXPECT_FALSE(parts[0].contentType.empty());
  EXPECT_EQ(parts[0].contentType, parts[1].contentType);
}

TEST_F(StaticFileHandlerTest, MultiRangeNoTopLevelContentRange) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
  // RFC 9110 §15.3.7.2: no Content-Range at the top level for multipart responses.
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).empty());
}

TEST_F(StaticFileHandlerTest, MultiRangeClosingBoundary) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  auto body = resp.bodyInMemory();
  // Body must end with closing boundary "--\r\n"
  EXPECT_TRUE(body.ends_with("--\r\n"));
}

TEST_F(StaticFileHandlerTest, MultiRangeThreeRanges) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-1, 4-5, 8-9");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 3U);
  EXPECT_EQ(parts[0].body, "01");
  EXPECT_EQ(parts[1].body, "45");
  EXPECT_EQ(parts[2].body, "89");
}

TEST_F(StaticFileHandlerTest, MultiRangeCoalescesOverlapping) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // Ranges 0-5 and 3-8 overlap; should be coalesced to 0-8
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-5, 3-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  // Coalesced to single range → uses simple Content-Range, not multipart
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).starts_with("bytes 0-8/"));
}

TEST_F(StaticFileHandlerTest, MultiRangeCoalescesAdjacent) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // Adjacent ranges 0-4 and 5-9 → coalesced to 0-9
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-4, 5-9");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  // Coalesced to single range → simple Content-Range
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).starts_with("bytes 0-9/"));
}

TEST_F(StaticFileHandlerTest, MultiRangePreservesRequestOrder) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // RFC 9110 §15.3.7.2 recommends preserving request order for multipart parts.
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=5-8, 0-3");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].contentRange, "bytes 5-8/10");
  EXPECT_EQ(parts[1].contentRange, "bytes 0-3/10");
}

TEST_F(StaticFileHandlerTest, MultiRangeSkipsUnsatisfiable) {
  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // One satisfiable (0-3) and one unsatisfiable (100-200)
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 100-200");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  // Only one satisfiable → single-range Content-Range
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).starts_with("bytes 0-3/"));
}

TEST_F(StaticFileHandlerTest, MultiRangeAllUnsatisfiable) {
  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=100-200, 300-400");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
}

TEST_F(StaticFileHandlerTest, MultiRangeExceedsMaxRanges) {
  const std::string fileContent(256, 'x');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.withMaxMultipartRanges(2);
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-1, 5-6, 10-11");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
  EXPECT_EQ(resp.bodyInMemory(), "Range Not Satisfiable\n");
}

TEST_F(StaticFileHandlerTest, MultiRangeZeroLimitReturns416) {
  const std::string fileContent(34, 'x');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.withMaxMultipartRanges(0);
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  std::string rangeHeader = "Range: bytes=";
  for (std::size_t rangeStart = 0; rangeStart < fileContent.size(); rangeStart += 2) {
    if (rangeStart != 0) {
      rangeHeader.append(",");
    }
    rangeHeader.append(std::to_string(rangeStart)).append("-").append(std::to_string(rangeStart));
  }
  buildReqWithHeaders(tmpFile.filename(), rangeHeader);
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
  const auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  EXPECT_EQ(parts.size(), 0);
}

TEST_F(StaticFileHandlerTest, MultiRangeIgnoresEmptyElementsWhenCountingLimit) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.withMaxMultipartRanges(2);
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=,,,0-1,,,,5-6,,,");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  const auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "01");
  EXPECT_EQ(parts[1].body, "56");
}

TEST_F(StaticFileHandlerTest, MultiRangeRejectsExcessiveEmptyElements) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  std::string rangeHeader = "Range: bytes=";
  rangeHeader.append(17, ',');
  rangeHeader.append("0-1");
  buildReqWithHeaders(tmpFile.filename(), rangeHeader);
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), "bytes */10");
  EXPECT_EQ(resp.bodyInMemory(), "Range Not Satisfiable\n");

  // The element after the last comma counts too: 16 commas separate 17 empty elements.
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=" + std::string(16, ','));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeRangeNotSatisfiable);
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=" + std::string(15, ','));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, MultiRangeSuffixSpec) {
  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // bytes=0-3, -3 → first=0-3, suffix=-3 → 7-9; two non-overlapping ranges
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, -3");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "0123");
  EXPECT_EQ(parts[1].body, "789");
}

TEST_F(StaticFileHandlerTest, MultiRangeWhitespace) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes= 0-3 , 5-8 ");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "0123");
  EXPECT_EQ(parts[1].body, "5678");
}

TEST_F(StaticFileHandlerTest, MultiRangeWithIfRangeMismatch) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8\r\nIf-Range: \"mismatch\"");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  // If-Range mismatch → full body (200)
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, MultiRangeOnEmptyFile) {
  const auto filePath = tmpDir.dirPath() / "empty.bin";
  {
    std::ofstream ofs(filePath);
  }
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders("empty.bin", "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
}

TEST_F(StaticFileHandlerTest, RangeDisabledByConfig) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.enableRange = false;
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  // Range disabled - advertise no support and return the full body.
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.headerValueOrEmpty(http::AcceptRanges), "none");
  EXPECT_EQ(resp.bodyInMemory(), fileContent);
}

TEST_F(StaticFileHandlerTest, MultiRangeSingleValidFromMulti) {
  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // Two ranges but one wholly inside the other → coalesced to single
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-8, 2-5");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  // Should use simple Content-Range, not multipart
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).starts_with("bytes 0-8/"));
}

TEST_F(StaticFileHandlerTest, MultiRangeExceedsMaxBodySize) {
  // Create a larger file and set a very small max body size
  const std::string fileContent(1024, 'A');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.withMaxMultipartBodySize(50);  // Very small — will trigger fallback
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-99, 200-299");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  // Exceeds maxMultipartBodySize → falls back to full 200
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, MultiRangeCorrectContentLength) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 5-8");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  // Content-Length should match actual body size
  auto body = resp.bodyInMemory();
  EXPECT_EQ(resp.bodyLength(), body.size());
}

TEST_F(StaticFileHandlerTest, MultiRangeOpenEndedSpec) {
  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // Open-ended range: 0-3 and 7-
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 7-");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "0123");
  EXPECT_EQ(parts[1].body, "789");
}

#ifdef AERONET_WANT_SENDFILE_PREAD_OVERRIDES
TEST_F(StaticFileHandlerTest, MultiRangeErrorFileRead) {
  test::FileSyscallHookGuard guard;

  const std::string fileContent = "0123456789";  // size 10
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  test::SetPreadPathActions(tmpFile.filePath().string(), {{-1, EIO}});

  // Open-ended range: 0-3 and 7-
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, 7-");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  // should fall through to full 200 response
  ASSERT_EQ(resp.status(), http::StatusCodeOK);
  auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_TRUE(parts.empty());
}
#endif

TEST_F(StaticFileHandlerTest, MultiRangeInvalidSubRange) {
  const std::string fileContent = "0123456789";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpFile.dirPath());

  // One valid, one syntactically invalid → whole request is Invalid → 416
  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-3, abc-5");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
  EXPECT_EQ(resp.bodyInMemory(), "Invalid Range\n");
}

TEST_F(StaticFileHandlerTest, ContentTypeResolverOverridesDefault) {
  const auto filePath = tmpDir.dirPath() / "resolver.txt";
  {
    std::ofstream ofs(filePath);
    ofs << "hello";
  }

  StaticFileConfig cfg;
  cfg.contentTypeResolver = [](std::string_view path) -> std::string_view {
    EXPECT_TRUE(path.ends_with("resolver.txt"));
    return "text/x-special";
  };
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq(filePath.filename().string());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/x-special");
}

TEST_F(StaticFileHandlerTest, UsesDefaultContentTypeWhenResolverEmpty) {
  const auto filePath = tmpDir.dirPath() / "default.bin";
  {
    std::ofstream ofs(filePath);
    ofs << "hello";
  }

  StaticFileConfig cfg;
  cfg.withDefaultContentType("application/x-default");
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq(filePath.filename().string());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/x-default");
}

TEST_F(StaticFileHandlerTest, ConditionalIfNoneMatchNotModified) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  // If-None-Match: * should match any etag and produce 304 when conditional handling is enabled
  buildReqWithHeaders(tmpFile.filename(), "If-None-Match: *");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
}

TEST_F(StaticFileHandlerTest, ConditionalIfMatch) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  // If-Match with non-matching token should trigger 412
  buildReqWithHeaders(tmpFile.filename(), "If-Match: \"nope\"");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);

  buildReqWithHeaders(tmpFile.filename(), "If-Match:  ");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);

  buildReqWithHeaders(tmpFile.filename(), "If-Match: a");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);

  buildReqWithHeaders(tmpFile.filename(), "If-Match: nope, ,*");  // matches any current etag
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
}

TEST_F(StaticFileHandlerTest, ConditionalIfMatchRejectsWeakValidators) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "If-Match: W/\"etag\"");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);

  buildReqWithHeaders(tmpFile.filename(), "If-Match: W/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);
}

TEST_F(StaticFileHandlerTest, ConditionalIfUnmodifiedSinceFailsWhenOutdated) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "If-Unmodified-Since: Sat, 01 Jan 2000 00:00:00 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePreconditionFailed);
  EXPECT_EQ(resp.bodyInMemory(), "Precondition Failed\n");
}

TEST_F(StaticFileHandlerTest, ConditionalIfModifiedSinceReturnsNotModified) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "If-Modified-Since: Thu, 31 Dec 2099 23:59:59 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
  EXPECT_EQ(resp.bodyInMemory(), "");
}

TEST_F(StaticFileHandlerTest, ConditionalIfNoneMatchParsesTokenLists) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse firstResp = handler(req);
  const std::string etag(firstResp.headerValueOrEmpty(http::ETag));
  ASSERT_FALSE(etag.empty());

  std::string header = "If-None-Match: \"bogus\", ";
  header.append(etag);
  buildReqWithHeaders(tmpFile.filename(), header);
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
}

TEST_F(StaticFileHandlerTest, NoLastModifiedWhenDisabledInConfig) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.addLastModified = false;
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  // When addLastModified is false the handler must not emit the Last-Modified header
  EXPECT_FALSE(resp.hasHeader(http::LastModified));
}

TEST_F(StaticFileHandlerTest, NoEtagWhenDisabledInConfig) {
  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  cfg.addEtag = false;
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  // When addEtag is false the handler must not emit the ETag header
  EXPECT_FALSE(resp.hasHeader(http::ETag));
}

TEST_F(StaticFileHandlerTest, HeaderCacheReturnsConsistentHeadersOnRepeatedRequests) {
  const auto filePath = tmpDir.dirPath() / "page.html";
  {
    std::ofstream(filePath, std::ios::binary) << "<html>hi</html>";
  }
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq("page.html");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r1 = handler(req);
  ASSERT_EQ(r1.status(), http::StatusCodeOK);
  const std::string etag1(r1.headerValueOrEmpty(http::ETag));
  const std::string lm1(r1.headerValueOrEmpty(http::LastModified));
  const std::string ct1(r1.headerValueOrEmpty(http::ContentType));
  ASSERT_FALSE(etag1.empty());
  ASSERT_FALSE(lm1.empty());
  EXPECT_EQ(ct1, "text/html");

  // Second request is served from the header cache and must produce byte-identical metadata and body.
  buildReq("page.html");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r2 = handler(req);
  ASSERT_EQ(r2.status(), http::StatusCodeOK);
  EXPECT_EQ(r2.headerValueOrEmpty(http::ETag), etag1);
  EXPECT_EQ(r2.headerValueOrEmpty(http::LastModified), lm1);
  EXPECT_EQ(r2.headerValueOrEmpty(http::ContentType), ct1);
  EXPECT_EQ(r2.bodyInMemory(), r1.bodyInMemory());
}

TEST_F(StaticFileHandlerTest, HeaderCacheInvalidatesWhenFileSizeChanges) {
  const auto filePath = tmpDir.dirPath() / "data.txt";
  {
    std::ofstream(filePath, std::ios::binary) << "AAAA";
  }
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq("data.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r1 = handler(req);
  const std::string etag1(r1.headerValueOrEmpty(http::ETag));
  ASSERT_FALSE(etag1.empty());

  // Overwrite with a different length: the file size component of the strong ETag must change.
  {
    std::ofstream(filePath, std::ios::binary | std::ios::trunc) << "BBBBBBBBBB";
  }

  buildReq("data.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r2 = handler(req);
  EXPECT_NE(r2.headerValueOrEmpty(http::ETag), etag1);
  EXPECT_EQ(r2.bodyInMemory(), "BBBBBBBBBB");
}

TEST_F(StaticFileHandlerTest, HeaderCacheInvalidatesWhenFileMtimeChanges) {
  const auto filePath = tmpDir.dirPath() / "same-size.txt";
  {
    std::ofstream(filePath, std::ios::binary) << "AAAA";
  }
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq("same-size.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r1 = handler(req);
  const std::string etag1(r1.headerValueOrEmpty(http::ETag));
  const std::string lm1(r1.headerValueOrEmpty(http::LastModified));
  ASSERT_FALSE(etag1.empty());

  // Same content (same size) but a different modification time must still invalidate the cached entry.
  std::filesystem::last_write_time(filePath, std::filesystem::last_write_time(filePath) + std::chrono::hours(48));

  buildReq("same-size.txt");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse r2 = handler(req);
  EXPECT_NE(r2.headerValueOrEmpty(http::ETag), etag1);
  EXPECT_NE(r2.headerValueOrEmpty(http::LastModified), lm1);
}

TEST_F(StaticFileHandlerTest, HeaderCacheDisabledServesCorrectly) {
  const auto filePath = tmpDir.dirPath() / "page.css";
  {
    std::ofstream(filePath, std::ios::binary) << "body{}";
  }
  StaticFileConfig cfg;
  cfg.withHeaderCacheCapacity(0);  // caching disabled
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  for (int idx = 0; idx < 3; ++idx) {
    buildReq("page.css");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    ASSERT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_FALSE(resp.headerValueOrEmpty(http::ETag).empty());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/css");
    EXPECT_EQ(resp.bodyInMemory(), "body{}");
  }
}

TEST_F(StaticFileHandlerTest, HeaderCacheBoundEvictsAndKeepsServingCorrectly) {
  const auto htmlPath = tmpDir.dirPath() / "a.html";
  const auto cssPath = tmpDir.dirPath() / "b.css";
  {
    std::ofstream(htmlPath, std::ios::binary) << "<html></html>";
  }
  {
    std::ofstream(cssPath, std::ios::binary) << "div{}";
  }

  StaticFileConfig cfg;
  cfg.withHeaderCacheCapacity(1);  // only one file fits in the cache
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  // Interleaving two files through a size-1 cache evicts the previous entry on every alternation, but each request
  // must still produce correct, distinct headers, and the cache must never exceed its configured capacity.
  for (int idx = 0; idx < 3; ++idx) {
    buildReq("a.html");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse htmlResp = handler(req);
    ASSERT_EQ(htmlResp.status(), http::StatusCodeOK);
    EXPECT_EQ(htmlResp.headerValueOrEmpty(http::ContentType), "text/html");
    EXPECT_FALSE(htmlResp.headerValueOrEmpty(http::ETag).empty());
    EXPECT_LE(headerCacheSize(handler), 1U);

    buildReq("b.css");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse cssResp = handler(req);
    ASSERT_EQ(cssResp.status(), http::StatusCodeOK);
    EXPECT_EQ(cssResp.headerValueOrEmpty(http::ContentType), "text/css");
    EXPECT_FALSE(cssResp.headerValueOrEmpty(http::ETag).empty());
    EXPECT_EQ(cssResp.bodyInMemory(), "div{}");
    EXPECT_LE(headerCacheSize(handler), 1U);
  }
}

TEST_F(StaticFileHandlerTest, HeaderCacheEvictsLeastRecentlyUsedEntry) {
  // Create more distinct files than the cache can hold.
  static constexpr int kNbFiles = 6;
  static constexpr std::size_t kCapacity = 3;
  for (int idx = 0; idx < kNbFiles; ++idx) {
    std::ofstream(tmpDir.dirPath() / ("f" + std::to_string(idx) + ".txt"), std::ios::binary) << "content-" << idx;
  }

  StaticFileConfig cfg;
  cfg.withHeaderCacheCapacity(kCapacity);
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  auto request = [&](int idx) {
    const std::string name = "f" + std::to_string(idx) + ".txt";
    buildReq(name);
    EXPECT_EQ(setHead(), http::StatusCodeOK);
    HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_EQ(resp.bodyInMemory(), "content-" + std::to_string(idx));
  };

  // Warm the cache to capacity with f0, f1, f2 (f0 is now the least-recently used).
  request(0);
  request(1);
  request(2);
  EXPECT_EQ(headerCacheSize(handler), kCapacity);

  // Touch f0 so it becomes most-recently used; f1 is now the LRU victim.
  request(0);

  // Insert f3: the cache is full, so the LRU entry (f1) must be evicted, not f0.
  request(3);
  EXPECT_EQ(headerCacheSize(handler), kCapacity);
  EXPECT_TRUE(headerCacheContains(handler, "f0.txt"));   // recently used → retained
  EXPECT_FALSE(headerCacheContains(handler, "f1.txt"));  // least-recently used → evicted
  EXPECT_TRUE(headerCacheContains(handler, "f3.txt"));   // newly inserted

  // Churn the remaining files; the cache must stay bounded and keep serving correct content.
  for (int idx = 0; idx < kNbFiles; ++idx) {
    request(idx);
    EXPECT_LE(headerCacheSize(handler), kCapacity);
  }
}

#ifdef AERONET_WANT_SENDFILE_PREAD_OVERRIDES
TEST_F(StaticFileHandlerTest, FileReadSizeFails) {
  test::FileSyscallHookGuard guard;

  std::string fileContent = "Hello";
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  StaticFileConfig cfg;
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  // Opened up to twice: without following links, then following them.
  test::gFstatSizes.setActions(tmpFile.filePath().string(), {-1, -1});

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeServiceUnavailable);
}

TEST_F(StaticFileHandlerTest, SmallFileReadAtFailure) {
  test::FileSyscallHookGuard guard;

  // Create a small file that should be inlined (below sendfileThreshold)
  std::string fileContent(1024, 'X');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  StaticFileConfig cfg;
  cfg.inlineFileThresholdBytes = 128UL * 1024;  // 128KB threshold, file is 1KB
  StaticFileHandler handler(tmpFile.dirPath(), cfg);

  // Simulate pread() failure with EIO
  test::SetPreadPathActions(tmpFile.filePath().string(), {{-1, EIO}});

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);

  // Should return 500 Internal Server Error when file read fails
  EXPECT_EQ(resp.status(), http::StatusCodeInternalServerError);
  EXPECT_EQ(resp.bodyInMemory(), "File read error\n");
}
#endif

// ---------------------------------------------------------------------------
// Conditional requests (RFC 9110 §13) against modification times with a sub-second part, as file systems store them.
// ---------------------------------------------------------------------------
namespace {

// 2026-01-01 12:00:00 UTC (a Thursday).
constexpr SysTimePoint kWholeSecondTime{
    std::chrono::sys_seconds{std::chrono::sys_days{std::chrono::year{2026} / std::chrono::January / 1}} +
    std::chrono::hours{12}};

void SetModificationTime(const std::filesystem::path& path, SysTimePoint tp) {
  std::filesystem::last_write_time(path, std::chrono::clock_cast<std::chrono::file_clock>(tp));
}

}  // namespace

// RFC 9110 §13.1.3: If-Modified-Since is false (304) when the last modification date is earlier than or equal to the
// date given. A client echoes the Last-Modified value, which has the one-second resolution of an HTTP-date, while the
// file system stores the modification time with a sub-second part.
TEST_F(StaticFileHandlerTest, IfModifiedSinceEqualToLastModifiedIsNotModified) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  SetModificationTime(tmpFile.filePath(), kWholeSecondTime + std::chrono::milliseconds{500});
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string lastModified(handler(req).headerValueOrEmpty(http::LastModified));
  ASSERT_EQ(lastModified, "Thu, 01 Jan 2026 12:00:00 GMT");

  buildReqWithHeaders(tmpFile.filename(), Format("If-Modified-Since: {}", lastModified));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotModified);

  // One second earlier: modified since.
  buildReqWithHeaders(tmpFile.filename(), "If-Modified-Since: Thu, 01 Jan 2026 11:59:59 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
}

// RFC 9110 §13.1.4: If-Unmodified-Since is true when the last modification date is earlier than or equal to the date
// given: echoing Last-Modified must not fail with 412.
TEST_F(StaticFileHandlerTest, IfUnmodifiedSinceEqualToLastModifiedSucceeds) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  SetModificationTime(tmpFile.filePath(), kWholeSecondTime + std::chrono::milliseconds{500});
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "If-Unmodified-Since: Thu, 01 Jan 2026 12:00:00 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);

  buildReqWithHeaders(tmpFile.filename(), "If-Unmodified-Since: Thu, 01 Jan 2026 11:59:59 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodePreconditionFailed);
}

// RFC 9110 §13.1.5: an If-Range date exactly matching Last-Modified is true: the range is served.
TEST_F(StaticFileHandlerTest, IfRangeDateEqualToLastModifiedServesTheRange) {
  test::ScopedTempFile tmpFile(tmpDir, "0123456789");
  SetModificationTime(tmpFile.filePath(), kWholeSecondTime + std::chrono::milliseconds{500});
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders(tmpFile.filename(), "Range: bytes=0-1\r\nIf-Range: Thu, 01 Jan 2026 12:00:00 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), "bytes 0-1/10");
}

// RFC 9110 §13.1.5: an If-Range date is true only when it exactly matches Last-Modified. Neither an earlier date (the
// file changed) nor a later one (the file was replaced by an older version, a rollback keeping modification times)
// serves a range of another representation.
TEST_F(StaticFileHandlerTest, IfRangeDateOtherThanLastModifiedIsFalse) {
  test::ScopedTempFile tmpFile(tmpDir, "0123456789");
  SetModificationTime(tmpFile.filePath(), kWholeSecondTime);
  StaticFileHandler handler(tmpDir.dirPath());

  for (std::string_view ifRange : {"Thu, 01 Jan 2026 13:00:00 GMT", "Thu, 01 Jan 2026 11:59:59 GMT", "W/\"x\""}) {
    SCOPED_TRACE(ifRange);
    buildReqWithHeaders(tmpFile.filename(), Format("Range: bytes=0-1\r\nIf-Range: {}", ifRange));
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentRange).empty());
  }
}

// RFC 9110 §13.1.2: If-None-Match uses the weak comparison: W/"x" matches "x". The server itself sends W/"x" when it
// compresses the response (see the compression guide). If-Match keeps the strong comparison.
TEST_F(StaticFileHandlerTest, IfNoneMatchUsesWeakComparison) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string etag(handler(req).headerValueOrEmpty(http::ETag));
  ASSERT_TRUE(etag.starts_with('"'));

  buildReqWithHeaders(tmpFile.filename(), Format("If-None-Match: \"other\", W/{}", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotModified);

  buildReqWithHeaders(tmpFile.filename(), Format("If-Match: W/{}", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodePreconditionFailed);
}

// If-None-Match lists that do not match: a single tag, a weak one, an empty element at the end.
TEST_F(StaticFileHandlerTest, IfNoneMatchNotMatching) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  StaticFileHandler handler(tmpDir.dirPath());

  for (std::string_view ifNoneMatch : {
           R"(If-None-Match: "other")",
           R"(If-None-Match: W/"other")",
           R"(If-None-Match: "other",)",
           R"(If-None-Match: W/)",
       }) {
    SCOPED_TRACE(ifNoneMatch);
    buildReqWithHeaders(tmpFile.filename(), ifNoneMatch);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
  }
}

// RFC 9110 §13.1.4 and §13.2.2 step 2: If-Unmodified-Since is ignored when the request has If-Match.
TEST_F(StaticFileHandlerTest, IfUnmodifiedSinceIgnoredWhenIfMatchIsPresent) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string etag(handler(req).headerValueOrEmpty(http::ETag));

  buildReqWithHeaders(tmpFile.filename(),
                      Format("If-Match: {}\r\nIf-Unmodified-Since: Sat, 01 Jan 2000 00:00:00 GMT", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeOK);
}

// RFC 9110 §13.1.4: an If-Unmodified-Since that is not a valid HTTP-date is ignored, and the evaluation goes on with
// If-None-Match (§13.2.2 step 3), or If-Modified-Since.
TEST_F(StaticFileHandlerTest, InvalidIfUnmodifiedSinceStillEvaluatesTheOtherPreconditions) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string etag(handler(req).headerValueOrEmpty(http::ETag));

  buildReqWithHeaders(tmpFile.filename(), Format("If-Unmodified-Since: not a date\r\nIf-None-Match: {}", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotModified);

  buildReqWithHeaders(tmpFile.filename(),
                      "If-Unmodified-Since: not a date\r\nIf-Modified-Since: Thu, 31 Dec 2099 23:59:59 GMT");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).status(), http::StatusCodeNotModified);
}

// RFC 9110 §5.6.7: a recipient parsing a timestamp in a field must accept the three HTTP-date formats.
TEST_F(StaticFileHandlerTest, ObsoleteHttpDateFormatsAreAccepted) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  SetModificationTime(tmpFile.filePath(), kWholeSecondTime);
  StaticFileHandler handler(tmpDir.dirPath());

  // 2027-01-01 00:00:00 GMT, a Friday, later than the modification time.
  for (std::string_view date :
       {"Fri, 01 Jan 2027 00:00:00 GMT", "Friday, 01-Jan-27 00:00:00 GMT", "Fri Jan  1 00:00:00 2027"}) {
    SCOPED_TRACE(date);
    buildReqWithHeaders(tmpFile.filename(), Format("If-Modified-Since: {}", date));
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotModified);
  }
}

// RFC 9110 §14.1.1: first-pos, last-pos and suffix-length are 1*DIGIT, without maximum. A last-pos beyond the length
// means the end of the representation (§14.1.2), and a suffix-length beyond it the whole representation.
TEST_F(StaticFileHandlerTest, RangeBoundsBeyond64BitsAreValid) {
  test::ScopedTempFile tmpFile(tmpDir, "0123456789");
  StaticFileHandler handler(tmpDir.dirPath());

  for (std::string_view range : {
           "Range: bytes=0-18446744073709551615",
           "Range: bytes=0-99999999999999999999",
           "Range: bytes=-99999999999999999999",
           "Range: bytes=4-18446744073709551614",
       }) {
    SCOPED_TRACE(range);
    buildReqWithHeaders(tmpFile.filename(), range);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange), range.ends_with('4') ? "bytes 4-9/10" : "bytes 0-9/10");
  }

  // A first-pos that large is past the end; digits followed by another char are still invalid.
  for (std::string_view range : {"Range: bytes=99999999999999999999-", "Range: bytes=0-99999999999999999999x"}) {
    SCOPED_TRACE(range);
    buildReqWithHeaders(tmpFile.filename(), range);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeRangeNotSatisfiable);
    EXPECT_EQ(resp.bodyInMemory(), range.ends_with('x') ? "Invalid Range\n" : "Range Not Satisfiable\n");
  }
}

#ifdef AERONET_POSIX
// A modification time beyond the range of the system clock (nanoseconds: 1678 to 2262) is clamped to it, instead of
// overflowing into a date of the past.
TEST_F(StaticFileHandlerTest, ModificationTimeBeyondClockRangeIsClamped) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  const std::chrono::sys_seconds year2300{std::chrono::sys_days{std::chrono::year{2300} / std::chrono::January / 1}};
  const struct timespec times[2]{{year2300.time_since_epoch().count(), 0}, {year2300.time_since_epoch().count(), 0}};
  ASSERT_EQ(::utimensat(AT_FDCWD, tmpFile.filePath().c_str(), times, 0), 0);
  StaticFileHandler handler(tmpDir.dirPath());

  buildReq(tmpFile.filename());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse resp = handler(req);
  if constexpr (std::is_same_v<SysDuration, std::chrono::nanoseconds>) {
    EXPECT_EQ(resp.headerValueOrEmpty(http::LastModified), "Fri, 11 Apr 2262 23:47:15 GMT");
  } else {
    EXPECT_EQ(resp.headerValueOrEmpty(http::LastModified), "Mon, 01 Jan 2300 00:00:00 GMT");
  }
}
#endif

// A listing truncated to maxEntriesToList keeps the first entries in the listing order, whatever the order of the
// directory, without sorting each new entry into the kept ones (which cost the number of entries times the limit, on
// the event loop thread): listing a quarter of the entries does not cost more than listing all of them.
TEST_F(StaticFileHandlerTest, TruncatedListingKeepsTheFirstEntriesAtLinearCost) {
#ifdef AERONET_WINDOWS
  // Creating and removing a file takes about 5 ms there: enough of them to check the listing, not its cost.
  static constexpr std::size_t kNbFiles = 400;
#else
  static constexpr std::size_t kNbFiles = 6000;
#endif
  static constexpr std::size_t kLimit = kNbFiles / 4;
  const auto dir = tmpDir.dirPath() / "big";
  std::filesystem::create_directory(dir);
  for (std::size_t fileIdx = 0; fileIdx < kNbFiles; ++fileIdx) {
    std::ofstream{dir / Format("f{:05}", fileIdx)};
  }
  std::filesystem::create_directory(dir / "z-subdir");  // directories first
  const auto timeListing = [this](std::size_t maxEntries, std::string& body) {
    StaticFileConfig cfg;
    cfg.enableDirectoryIndex = true;
    cfg.maxEntriesToList = maxEntries;
    StaticFileHandler handler(tmpDir.dirPath(), std::move(cfg));
    buildReq("big/");
    EXPECT_EQ(setHead(), http::StatusCodeOK);
    const auto start = std::chrono::steady_clock::now();
    const HttpResponse resp = handler(req);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    body.assign(resp.bodyInMemory());
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
  };
  std::string fullBody;
  std::string body;
  (void)timeListing(kNbFiles + 1, fullBody);  // warms the directory entry cache
  const auto withinBound = [](std::chrono::milliseconds truncated, std::chrono::milliseconds full) {
    return truncated < (2 * full) + std::chrono::milliseconds{100};
  };
  // A pause of the machine during a listing (a busy CI runner, an antivirus scanning the new files) is not its cost:
  // both listings are measured again, a few times at most, until one run is free of it. A cost that is not linear
  // exceeds the bound in every run.
  static constexpr int kMaxRuns = 5;
  std::chrono::milliseconds fullListing{};
  std::chrono::milliseconds truncatedListing{};
  for (int run = 0; run < kMaxRuns; ++run) {
    fullListing = timeListing(kNbFiles + 1, fullBody);
    truncatedListing = timeListing(kLimit, body);
    if (withinBound(truncatedListing, fullListing)) {
      break;
    }
  }
  EXPECT_FALSE(fullBody.contains("Listing truncated"));
  EXPECT_TRUE(withinBound(truncatedListing, fullListing))
      << "truncated listing: " << truncatedListing.count() << " ms, full listing: " << fullListing.count() << " ms";

  EXPECT_TRUE(body.contains(Format("Listing truncated after {} entries.", kLimit)));
  EXPECT_LT(body.find("z-subdir"), body.find("f00000"));
  EXPECT_TRUE(body.contains(Format("f{:05}", kLimit - 2)));
  EXPECT_FALSE(body.contains(Format("f{:05}", kLimit - 1)));
  EXPECT_EQ(test::countOccurrences(body, "<tr><td class=\"name\">"), static_cast<int>(kLimit) + 1);  // with ".."
}

#ifdef AERONET_LINUX
// Without openat2(), the links of the path are resolved after the opening.
TEST_F(StaticFileHandlerTest, SystemsWithoutOpenat2) {
  const auto root = tmpDir.dirPath() / "root";
  std::filesystem::create_directory(root);
  std::ofstream(root / "file") << "content";
  std::ofstream(tmpDir.dirPath() / "secret") << "secret";
  std::filesystem::create_symlink(root / "file", root / "link");
  std::filesystem::create_symlink(tmpDir.dirPath() / "secret", root / "link-outside");
  for (const int error : {ENOSYS, EPERM, EINVAL}) {
    gOpenat2Error.store(error);
    StaticFileHandler handler(root);
    for (const auto& [name, body] :
         {std::pair{"file", "content"}, {"link", "content"}, {"link-outside", ""}, {"none", ""}}) {
      buildReq(name);
      ASSERT_EQ(setHead(), http::StatusCodeOK);
      const HttpResponse resp = handler(req);
      EXPECT_EQ(resp.status(), *body == '\0' ? http::StatusCodeNotFound : http::StatusCodeOK) << name << ' ' << error;
      EXPECT_EQ(resp.bodyInMemory(), body) << name << ' ' << error;
    }
  }
  gOpenat2Error.store(0);
}
#endif

#ifdef AERONET_POSIX
// The root of the file system already ends with a separator.
TEST_F(StaticFileHandlerTest, RootOfTheFileSystem) {
  const auto path = std::filesystem::canonical(tmpDir.dirPath()) / "file";
  std::ofstream(path) << "content";
  StaticFileHandler handler("/");
  buildReq(path.relative_path().string());
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  EXPECT_EQ(handler(req).bodyInMemory(), "content");
}

// A revalidation is answered from the cached headers of the unchanged file, without opening it.
TEST_F(StaticFileHandlerTest, RevalidationDoesNotOpenTheFile) {
  test::FileSyscallHookGuard guard;
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  const std::string path = tmpFile.filePath().string();
  StaticFileHandler handler(tmpDir.dirPath());
  const auto get = [&](std::string_view extraHeaders) {
    buildReqWithHeaders(tmpFile.filename(), extraHeaders);
    EXPECT_EQ(setHead(), http::StatusCodeOK);
    return handler(req);
  };
  const std::string etag(get({}).headerValueOrEmpty(http::ETag));

  // Any opening would fail.
  test::gFstatSizes.setActions(path, {-EIO, -EIO});
  const HttpResponse notModified = get("If-None-Match: " + etag);
  EXPECT_EQ(notModified.status(), http::StatusCodeNotModified);
  EXPECT_EQ(notModified.headerValueOrEmpty(http::ETag), etag);
  EXPECT_FALSE(notModified.headerValueOrEmpty(http::LastModified).empty());
  EXPECT_EQ(get("If-Match: \"other\"").status(), http::StatusCodePreconditionFailed);
  EXPECT_EQ(get("If-Modified-Since: Fri, 01 Jan 2100 00:00:00 GMT").status(), http::StatusCodeNotModified);
  EXPECT_EQ(test::gFstatSizes.size(path), 2U);
  test::gFstatSizes.reset();
  EXPECT_EQ(get("If-Modified-Since: not a date").status(), http::StatusCodeOK);

  // The cached headers would answer 304, but the file changed.
  std::ofstream(tmpFile.filePath(), std::ios::app) << ", world";
  const HttpResponse modified = get("If-None-Match: " + etag);
  EXPECT_EQ(modified.status(), http::StatusCodeOK);
  EXPECT_EQ(modified.bodyInMemory(), "Hello, world");
  EXPECT_NE(modified.headerValueOrEmpty(http::ETag), etag);
}
#endif

#ifdef AERONET_LINUX
// The file exists, but cannot be opened: neither missing, nor a directory without index file. The errors of fstat() are
// only played where the path of a descriptor is known (/proc).
TEST_F(StaticFileHandlerTest, FileThatCannotBeOpened) {
  test::FileSyscallHookGuard guard;
  std::filesystem::create_directory(tmpDir.dirPath() / "dir");
  std::ofstream(tmpDir.dirPath() / "dir" / "index.html") << "index";
  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  for (const std::string_view requested : {"dir/index.html", "dir/"}) {
    // Opened up to twice: without following links, then following them.
    test::gFstatSizes.setActions((tmpDir.dirPath() / "dir" / "index.html").string(), {-EIO, -EIO});
    buildReq(requested);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    test::LogCapture capture;
    const HttpResponse resp = handler(req);
    // Before the checks: their failures are written to the captured stdout too.
    const std::string logs = capture.take();
    EXPECT_EQ(resp.status(), http::StatusCodeServiceUnavailable) << requested;
    EXPECT_TRUE(logs.contains("Unable to open the file of")) << requested << ": " << logs;
    test::gFstatSizes.reset();
  }
}
#endif

TEST_F(StaticFileHandlerTest, PathTooLongIsNotFound) {
  test::ScopedTempFile tmpFile(tmpDir, "Hello");
  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(tmpDir.dirPath(), cfg);
  // At most 4096 bytes with its null terminator, "index.html" included for a directory.
  const std::size_t maxSize = 4095U - (tmpDir.dirPath().string().size() + 1U);
  for (const std::size_t size :
       {maxSize - 10U, maxSize - 1U, maxSize, maxSize + 1U, std::size_t{4096}, std::size_t{4200}}) {
    for (const std::string_view end : {"a", "/"}) {
      buildReq(std::string(size - 1U, 'a').append(end));
      ASSERT_EQ(setHead(8192U), http::StatusCodeOK);
      EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << size << end;
    }
  }
  // Only the segments that count do.
  std::string dots;
  for (int count = 0; count < 2500; ++count) {
    dots.append("./");
  }
  buildReq(dots.append(tmpFile.filename()));
  ASSERT_EQ(setHead(8192U), http::StatusCodeOK);
  EXPECT_EQ(handler(req).bodyInMemory(), "Hello");
}

TEST_F(StaticFileHandlerTest, HiddenIndexFileIsServedAsOtherHiddenFiles) {
  std::filesystem::create_directory(tmpDir.dirPath() / "dir");
  std::ofstream(tmpDir.dirPath() / "dir" / ".index.html") << "hidden";
  for (const bool showHiddenFiles : {false, true}) {
    StaticFileConfig cfg;
    cfg.withDefaultIndex(".index.html");
    cfg.showHiddenFiles = showHiddenFiles;
    StaticFileHandler handler(tmpDir.dirPath(), cfg);
    buildReq("dir/");
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).bodyInMemory(), showHiddenFiles ? "hidden" : "");
  }
}

// A symbolic link answered 404 (leading outside of the root, to a hidden name, or dangling) is left out of the listing
// of its directory, which does not describe its target. A link inside of the root is listed as its target: a link to a
// directory as a directory.
TEST_F(StaticFileHandlerTest, ListingLeavesOutLinksAnswered404) {
  const auto root = tmpDir.dirPath() / "root";
  const auto outside = tmpDir.dirPath() / "outside";
  std::filesystem::create_directories(root / "real-dir");
  std::filesystem::create_directories(outside);
  writeFileWithSize(outside / "secret.bin", 3584);  // 3.5 KiB
  writeFileWithSize(root / ".hidden.bin", 1536);    // 1.5 KiB
  writeFileWithSize(root / "inside.bin", 2560);     // 2.5 KiB
  std::error_code ec;
  std::filesystem::create_symlink(outside / "secret.bin", root / "link-outside.bin", ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  std::filesystem::create_symlink(root / ".hidden.bin", root / "link-hidden.bin");
  std::filesystem::create_symlink(root / "inside.bin", root / "link-inside.bin");
  std::filesystem::create_directory_symlink(root / "real-dir", root / "link-dir");
  StaticFileConfig cfg;
  cfg.enableDirectoryIndex = true;
  StaticFileHandler handler(root, std::move(cfg));

  for (std::string_view path : {"link-outside.bin", "link-hidden.bin"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << path;
  }

  buildReq("");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const HttpResponse listing = handler(req);
  ASSERT_EQ(listing.status(), http::StatusCodeOK);
  const std::string_view body = listing.bodyInMemory();
  EXPECT_FALSE(body.contains("link-outside.bin")) << body;
  EXPECT_FALSE(body.contains("3.5 KiB")) << body;
  EXPECT_FALSE(body.contains("link-hidden.bin")) << body;
  EXPECT_FALSE(body.contains("1.5 KiB")) << body;
  EXPECT_EQ(test::countOccurrences(body, "2.5 KiB"), 2);  // inside.bin and link-inside.bin
  EXPECT_TRUE(body.contains(R"(<a href="link-dir/" class="dir">)")) << body;
}

// Offsets and lengths above 4 GiB (a sparse file): single range, suffix range and multipart parts read with pread().
TEST_F(StaticFileHandlerTest, RangesBeyond4GiB) {
  static constexpr std::uint64_t kFileSize = (5ULL << 30U) + 7U;
  static constexpr std::uint64_t kMarkerOffset = (4ULL << 30U) + 10U;
  const auto filePath = tmpDir.dirPath() / "sparse.bin";
  {
    std::ofstream ofs(filePath, std::ios::binary);
  }
  std::filesystem::resize_file(filePath, kFileSize);
  {
    std::fstream ofs(filePath, std::ios::binary | std::ios::in | std::ios::out);
    ofs.seekp(static_cast<std::streamoff>(kMarkerOffset));
    ofs << "ABC";
  }
  StaticFileHandler handler(tmpDir.dirPath());

  buildReqWithHeaders("sparse.bin", Format("Range: bytes={}-{}", kMarkerOffset, kMarkerOffset + 2));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange),
            Format("bytes {}-{}/{}", kMarkerOffset, kMarkerOffset + 2, kFileSize));
  ASSERT_NE(resp.file(), nullptr);

  buildReqWithHeaders("sparse.bin", "Range: bytes=-3");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentRange),
            Format("bytes {}-{}/{}", kFileSize - 3, kFileSize - 1, kFileSize));

  buildReqWithHeaders("sparse.bin", Format("Range: bytes=0-1,{}-{}", kMarkerOffset, kMarkerOffset + 2));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  ASSERT_EQ(resp.status(), http::StatusCodePartialContent);
  const auto parts = ParseMultipartByteranges(resp.headerValueOrEmpty(http::ContentType), resp.bodyInMemory());
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[1].contentRange, Format("bytes {}-{}/{}", kMarkerOffset, kMarkerOffset + 2, kFileSize));
  EXPECT_EQ(parts[1].body, "ABC");
}

// The index file of a directory requested without its trailing slash is not served at that URL, where the relative
// references of the page would resolve against the parent directory (RFC 3986 §5.2: "style.css" in /docs/index.html
// served as /docs resolves to /style.css): the path is redirected to the URL with the slash, as for a listing. A
// directory answered 404 once redirected (a link leading outside of the root) is not redirected.
TEST_F(StaticFileHandlerTest, IndexOfDirectoryWithoutTrailingSlashRedirects) {
  const auto root = tmpDir.dirPath() / "root";
  const auto dirPath = root / "docs";
  std::filesystem::create_directories(dirPath);
  std::ofstream(dirPath / "index.html") << R"(<link rel="stylesheet" href="style.css">)";
  const auto outside = tmpDir.dirPath() / "outside";
  std::filesystem::create_directories(outside);
  std::ofstream(outside / "index.html") << "outside";
  StaticFileHandler handler(root);

  buildReq("docs");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  HttpResponse resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), "/docs/");

  buildReq("docs/");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  resp = handler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);

  std::error_code ec;
  std::filesystem::create_directory_symlink(outside, root / "link-outside", ec);
  if (ec) {
    GTEST_SKIP() << "Symlink creation requires elevated privileges: " << ec.message();
  }
  for (std::string_view path : {"link-outside", "link-outside/"}) {
    buildReq(path);
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    EXPECT_EQ(handler(req).status(), http::StatusCodeNotFound) << path;
  }
}

// RFC 9110 §15.4.5: a 304 carries the ETag and Vary of the 200 it stands for. A file read into the response is
// compressed for a client accepting a coding, its ETag made weak and Accept-Encoding listed in its Vary; a file sent
// from the disk (over inlineFileThresholdBytes) or of a type not compressed keeps its strong ETag without Vary.
TEST_F(StaticFileHandlerTest, NotModifiedCarriesTheValidatorsOfTheCompressedResponse) {
  if constexpr (!zlibEnabled()) {
    GTEST_SKIP();
  }
  compressionConfig.minBytes = 32;
  compressionConfig.contentTypeAllowList.append("text/html");
  const auto writeText = [this](std::string_view name) {
    std::ofstream ofs(tmpDir.dirPath() / name);
    for (int lineIdx = 0; lineIdx < 100; ++lineIdx) {
      ofs << "<p>static page line " << lineIdx << "</p>\n";
    }
  };
  writeText("page.html");
  writeText("page.bin");  // application/octet-stream, not in the allow list
  StaticFileConfig cfg;
  cfg.withInlineFileThresholdBytes(4096);
  StaticFileHandler handler(tmpDir.dirPath(), cfg);

  buildReq("page.html");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string etag(handler(req).headerValueOrEmpty(http::ETag));
  ASSERT_TRUE(etag.starts_with('"'));
  buildReq("page.bin");
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  const std::string binEtag(handler(req).headerValueOrEmpty(http::ETag));

  struct Case {
    std::string_view file;
    std::string_view acceptEncoding;
    bool varyUncompressed;
    bool weak;
    bool vary;
  };
  static constexpr Case kCases[]{
      {"page.html", "gzip", false, true, true},
      {"page.html", "identity", false, false, false},
      {"page.html", "identity", true, false, true},  // addVaryAcceptEncodingToUncompressed
      {"page.bin", "gzip", false, false, false},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(Format("{} {} {}", tc.file, tc.acceptEncoding, tc.varyUncompressed));
    compressionConfig.addVaryAcceptEncodingToUncompressed = tc.varyUncompressed;
    const std::string& fileEtag = tc.file == "page.html" ? etag : binEtag;
    buildReqWithHeaders(tc.file, Format("Accept-Encoding: {}\r\nIf-None-Match: W/{}", tc.acceptEncoding, fileEtag));
    ASSERT_EQ(setHead(), http::StatusCodeOK);
    setNegotiatedEncoding(tc.acceptEncoding == "gzip" ? Encoding::gzip : Encoding::none);
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), tc.weak ? Format("W/{}", fileEtag) : fileEtag);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), tc.vary ? "accept-encoding" : "");
  }

  // Without addVaryAcceptEncodingHeader: compressed, no Vary.
  buildReqWithHeaders("page.html", Format("Accept-Encoding: gzip\r\nIf-None-Match: {}", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  setNegotiatedEncoding(Encoding::gzip, /*addVaryAcceptEncoding=*/false);
  {
    const HttpResponse resp = handler(req);
    EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), Format("W/{}", etag));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).empty());
  }

  // Over inlineFileThresholdBytes: sent from the file, never compressed.
  compressionConfig.addVaryAcceptEncodingToUncompressed = false;
  cfg.withInlineFileThresholdBytes(16);
  StaticFileHandler fileHandler(tmpDir.dirPath(), cfg);
  buildReqWithHeaders("page.html", Format("Accept-Encoding: gzip\r\nIf-None-Match: {}", etag));
  ASSERT_EQ(setHead(), http::StatusCodeOK);
  setNegotiatedEncoding(Encoding::gzip);
  const HttpResponse resp = fileHandler(req);
  EXPECT_EQ(resp.status(), http::StatusCodeNotModified);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), etag);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).empty());
}

}  // namespace aeronet
