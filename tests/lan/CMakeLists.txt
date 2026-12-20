# LAN tests (AERONET_BUILD_LAN_TESTS): aeronet-lan-server runs on a host, lan_test on another one of the same network.
# See docs/development/testing.md#lan-tests.

# The server, linked into its executable and into lan_test, which starts it in process without AERONET_LAN_HOST.
add_library(aeronet_lan_support STATIC lan-payload.cpp lan-server.cpp)
AeronetSetProjectProperties(aeronet_lan_support)
target_include_directories(aeronet_lan_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(aeronet_lan_support PUBLIC aeronet_server aeronet_basic_test_support)

AeronetAddProjectExecutable(aeronet-lan-server lan-server-main.cpp)
target_link_libraries(aeronet-lan-server PRIVATE aeronet_lan_support)

AeronetAddProjectExecutable(lan_test lan_test.cpp)
target_link_libraries(lan_test PRIVATE aeronet_lan_support aeronet aeronet_test_support GTest::gmock_main)
_aeronet_reuse_test_pch(lan_test)

# Without AERONET_LAN_HOST, against the server started in process on loopback: checks the scenarios themselves, with
# the expectations of a local peer.
add_test(NAME lan_test COMMAND lan_test)
set_tests_properties(lan_test PROPERTIES ENVIRONMENT "AERONET_LAN_HOST=")
