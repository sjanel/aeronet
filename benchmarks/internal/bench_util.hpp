#pragma once

#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/test_util.hpp"

namespace aeronet::bench_util {

using ClientConnection = ::aeronet::test::ClientConnection;  // re-export

inline void sendAll(NativeHandle fd, std::string_view data) { test::sendAll(fd, data); }

inline std::string recvWithTimeout(NativeHandle fd, std::chrono::milliseconds total = std::chrono::milliseconds(200)) {
  return test::recvWithTimeout(fd, total);
}

}  // namespace aeronet::bench_util
