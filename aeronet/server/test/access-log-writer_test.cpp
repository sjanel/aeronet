#include "aeronet/access-log-writer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef AERONET_POSIX
#define AERONET_WANT_READ_WRITE_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

#include "aeronet/access-log-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/temp-file.hpp"

namespace aeronet {
namespace {

RequestMetrics MakeSampleMetrics() {
  RequestMetrics metrics;
  metrics.status = 200;
  metrics.method = http::Method::GET;
  metrics.version = http::Version(1, 1);
  metrics.reusedConnection = false;
  metrics.path = "/api/test";
  metrics.clientIp = "192.168.1.42";
  metrics.userAgent = "TestAgent/1.0";
  metrics.bytesIn = 128;
  metrics.bytesOut = 4096;
  metrics.duration = std::chrono::microseconds(1500);
  return metrics;
}

class AccessLogWriterTest : public ::testing::Test {
 protected:
  std::string readLogFile() {
    std::ifstream ifs(_tmpFile);
    std::stringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
  }

  test::ScopedTempDir _tmpDir;
  std::filesystem::path _tmpFile{_tmpDir.dirPath() / "access-log-test.log"};
};

TEST_F(AccessLogWriterTest, SinkNoneProducesNoOutput) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::None;
  config.format = AccessLogConfig::Format::CLF;

  AccessLogWriter writer(config);
  EXPECT_FALSE(writer);
  writer.flush();
  // No crash, no file created
  EXPECT_FALSE(std::filesystem::exists(_tmpFile));
}

TEST_F(AccessLogWriterTest, CLFFormatToFile) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;
  auto tmpFileStr = _tmpFile.string();
  config.filePath.assign(tmpFileStr.data(), tmpFileStr.size());

  {
    AccessLogWriter writer(config);
    writer.log(MakeSampleMetrics());
    writer.flush();
  }

  auto content = readLogFile();
  ASSERT_FALSE(content.empty());

  // CLF line should contain these elements
  EXPECT_TRUE(content.contains("192.168.1.42")) << content;
  EXPECT_TRUE(content.contains("GET")) << content;
  EXPECT_TRUE(content.contains("/api/test")) << content;
  EXPECT_TRUE(content.contains("HTTP/1.1")) << content;
  EXPECT_TRUE(content.contains("200")) << content;
  EXPECT_TRUE(content.contains("4096")) << content;
  EXPECT_TRUE(content.contains("TestAgent/1.0")) << content;
  EXPECT_TRUE(content.contains(" - - [")) << content;
  // Ends with newline
  EXPECT_EQ(content.back(), '\n');
}

TEST_F(AccessLogWriterTest, JSONFormatToFile) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::JSON;
  auto tmpFileStr = _tmpFile.string();
  config.filePath.assign(tmpFileStr.data(), tmpFileStr.size());

  {
    AccessLogWriter writer(config);
    writer.log(MakeSampleMetrics());
    writer.flush();
  }

  auto content = readLogFile();
  ASSERT_FALSE(content.empty());

  // JSON line should contain key-value pairs
  EXPECT_TRUE(content.contains(R"("method":"GET")")) << content;
  EXPECT_TRUE(content.contains(R"("path":"/api/test")")) << content;
  EXPECT_TRUE(content.contains(R"("status":200)")) << content;
  EXPECT_TRUE(content.contains(R"("bytesOut":4096)")) << content;
  EXPECT_TRUE(content.contains(R"("ip":"192.168.1.42")")) << content;
  EXPECT_TRUE(content.contains(R"("ua":"TestAgent/1.0")")) << content;
  EXPECT_TRUE(content.contains(R"("durationUs":)")) << content;
  EXPECT_TRUE(content.contains(R"("ts":)")) << content;
  // Ends with newline
  EXPECT_EQ(content.back(), '\n');
}

TEST_F(AccessLogWriterTest, MultipleLogEntriesAppend) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;
  config.filePath = _tmpFile.string();

  {
    AccessLogWriter writer(config);
    auto metrics = MakeSampleMetrics();
    writer.log(metrics);
    metrics.path = "/second";
    metrics.status = 404;
    writer.log(metrics);
    writer.flush();
  }

  auto content = readLogFile();
  EXPECT_TRUE(content.contains("/api/test")) << content;
  EXPECT_TRUE(content.contains("/second")) << content;
  EXPECT_TRUE(content.contains("404")) << content;
}

TEST_F(AccessLogWriterTest, DestructorFlushes) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;
  config.filePath = _tmpFile.string();

  {
    AccessLogWriter writer(config);
    writer.log(MakeSampleMetrics());
    // No explicit flush - destructor should flush
  }

  auto content = readLogFile();
  EXPECT_FALSE(content.empty());
  EXPECT_TRUE(content.contains("/api/test")) << content;
}

TEST_F(AccessLogWriterTest, EmptyPathAndUserAgent) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;
  config.filePath = _tmpFile.string();

  {
    AccessLogWriter writer(config);
    RequestMetrics metrics = MakeSampleMetrics();
    metrics.path = "/";
    metrics.userAgent = "";
    writer.log(metrics);
    writer.flush();
  }

  auto content = readLogFile();
  ASSERT_FALSE(content.empty());
  EXPECT_TRUE(content.contains("GET / HTTP/1.1")) << content;
}

// A decoded path may hold line breaks and quotes: they can forge neither a line nor a field.
TEST_F(AccessLogWriterTest, FieldsOfTheClientAreEscaped) {
  RequestMetrics metrics = MakeSampleMetrics();
  metrics.path = "/a\" 200 0\r\n10.0.0.1 - - [forged]";
  metrics.clientIp = "1.2.3.4\"\\";
  metrics.userAgent = R"(x","ip":"6.6.6.6)";

  for (const auto format : {AccessLogConfig::Format::CLF, AccessLogConfig::Format::JSON}) {
    SCOPED_TRACE(static_cast<int>(format));
    AccessLogConfig config;
    config.sink = AccessLogConfig::Sink::File;
    config.format = format;
    config.filePath = _tmpFile.string();
    {
      AccessLogWriter writer(config);
      writer.log(metrics);
    }

    const std::string content = readLogFile();
    std::filesystem::remove(_tmpFile);
    EXPECT_EQ(std::ranges::count(content, '\n'), 1) << content;
    static constexpr std::string_view kEscapedPath = R"(/a\" 200 0\r\n10.0.0.1 - - [forged])";
    static constexpr std::string_view kEscapedUserAgent = R"(x\",\"ip\":\"6.6.6.6)";
    if (format == AccessLogConfig::Format::CLF) {
      EXPECT_TRUE(content.starts_with(R"(1.2.3.4\"\\ - - [)")) << content;
      EXPECT_TRUE(content.contains(Format(R"("GET {} HTTP/1.1" 200 4096 "-" "{}")", kEscapedPath, kEscapedUserAgent)))
          << content;
    } else {
      EXPECT_TRUE(content.contains(Format(R"("path":"{}","status":200)", kEscapedPath))) << content;
      EXPECT_TRUE(content.ends_with(Format("\"ip\":\"1.2.3.4\\\"\\\\\",\"ua\":\"{}\"}}\n", kEscapedUserAgent)))
          << content;
    }
  }
}

TEST_F(AccessLogWriterTest, FileSinkThrowsWhenOpenFails) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;

  // Use a directory path to force file-open failure while keeping filePath non-empty.
  config.filePath = std::filesystem::temp_directory_path().string();

  EXPECT_THROW(static_cast<void>(AccessLogWriter(config)), std::runtime_error);
}

TEST_F(AccessLogWriterTest, StdoutSinkConstructionWithoutFilePath) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::Stdout;
  config.format = AccessLogConfig::Format::CLF;

  AccessLogWriter writer(config);
  EXPECT_TRUE(writer);
}

TEST_F(AccessLogWriterTest, LogAutoFlushesWhenThresholdReached) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = AccessLogConfig::Format::CLF;
  config.filePath = _tmpFile.string();

  RequestMetrics metrics = MakeSampleMetrics();
  std::string largeUa(9000, 'x');
  metrics.userAgent = largeUa;

  AccessLogWriter writer(config);
  writer.log(metrics);

  // No explicit flush: log() should auto-flush because payload exceeds threshold.
  auto content = readLogFile();
  EXPECT_FALSE(content.empty());
}

#ifdef AERONET_POSIX
TEST_F(AccessLogWriterTest, FlushStdoutHandlesPartialWrites) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::Stdout;
  config.format = AccessLogConfig::Format::CLF;

  AccessLogWriter writer(config);
  RequestMetrics metrics = MakeSampleMetrics();
  std::string mediumUa(200, 'y');
  metrics.userAgent = mediumUa;
  writer.log(metrics);

  // Force write(1, ...) to return a partial result first, then complete.
  test::PushWriteAction(1, {10, 0});
  test::PushWriteAction(1, {8000, 0});
  writer.flush();

  test::ResetIoActions();
}

TEST_F(AccessLogWriterTest, FlushWriteErrorDisablesWriter) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::Stdout;
  config.format = AccessLogConfig::Format::CLF;

  AccessLogWriter writer(config);
  writer.log(MakeSampleMetrics());

  // Simulate write failure for stdout fd.
  test::PushWriteAction(1, {-1, EIO});
  writer.flush();
  EXPECT_FALSE(writer);

  test::ResetIoActions();
}
#endif

}  // namespace
}  // namespace aeronet
