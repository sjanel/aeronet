#pragma once

#include <gtest/gtest.h>

#include "aeronet/test_server_fixture.hpp"

namespace aeronet::test {

// Isolates the tests of an executable that share a server: before each test, the server is brought back to its state at
// the construction of this object (see TestServer::restore()). To declare after the server and its initial routes:
//   test::TestServer ts;
//   const test::ResetBeforeEachTest resetTs(ts);
class ResetBeforeEachTest {
 public:
  explicit ResetBeforeEachTest(TestServer& server) noexcept {
    // GoogleTest takes the ownership of the listener. A failed allocation ends the executable, before its tests.
    // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new)
    ::testing::UnitTest::GetInstance()->listeners().Append(new Listener(server));
  }

 private:
  class Listener : public ::testing::EmptyTestEventListener {
   public:
    explicit Listener(TestServer& server) : _server(server), _initialState(server.snapshot()) {}

    void OnTestStart([[maybe_unused]] const ::testing::TestInfo& info) override { _server.restore(_initialState); }

   private:
    TestServer& _server;
    TestServer::Snapshot _initialState;
  };
};

}  // namespace aeronet::test
