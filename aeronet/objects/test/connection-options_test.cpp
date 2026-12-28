#include "aeronet/connection-options.hpp"

#include <gtest/gtest.h>

#include <initializer_list>
#include <string_view>

namespace aeronet::http {

namespace {

ConnectionOptions Scan(std::initializer_list<std::string_view> values) {
  ConnectionOptions options;
  for (const std::string_view value : values) {
    ScanConnectionTokens(value, options);
  }
  return options;
}

}  // namespace

// Without close nor keep-alive option, the version decides.
TEST(ConnectionOptions, PersistsByDefaultWithHttp11Only) {
  for (const std::string_view value : {"", ",", "Upgrade", "closed", "keep-alive2", "x-close, foo", "\"a, close\""}) {
    const ConnectionOptions options = Scan({value});
    EXPECT_FALSE(options.close) << value;
    EXPECT_FALSE(options.keepAlive) << value;
    EXPECT_TRUE(options.persists(true)) << value;
    EXPECT_FALSE(options.persists(false)) << value;
  }
}

TEST(ConnectionOptions, KeepAlivePersistsWithAnyVersion) {
  for (const std::string_view value :
       {"keep-alive", "Keep-Alive", "keep-alive, Upgrade", "foo ,\tKEEP-ALIVE", ",keep-alive,"}) {
    const ConnectionOptions options = Scan({value});
    EXPECT_FALSE(options.close) << value;
    EXPECT_TRUE(options.keepAlive) << value;
    EXPECT_TRUE(options.persists(true)) << value;
    EXPECT_TRUE(options.persists(false)) << value;
  }
}

TEST(ConnectionOptions, CloseWinsWhereverItIs) {
  for (const std::string_view value :
       {"close", "CLOSE", "close, foo", "foo,close", "close,", "keep-alive, close", "Close ,\tkeep-alive"}) {
    const ConnectionOptions options = Scan({value});
    EXPECT_TRUE(options.close) << value;
    EXPECT_FALSE(options.persists(true)) << value;
    EXPECT_FALSE(options.persists(false)) << value;
  }
}

// The options of repeated fields accumulate.
TEST(ConnectionOptions, RepeatedFields) {
  EXPECT_FALSE(Scan({"close", "keep-alive"}).persists(true));
  EXPECT_FALSE(Scan({"keep-alive", "close"}).persists(true));
  EXPECT_FALSE(Scan({"close", ""}).persists(true));
  EXPECT_TRUE(Scan({"keep-alive", "Upgrade"}).persists(false));
}

}  // namespace aeronet::http
