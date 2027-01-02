# Fuzz tests (FuzzTest, AERONET_BUILD_FUZZ_TESTS): see docs/development/testing.md#fuzzing.

# Builds all the fuzz tests, and only them: 'cmake --build <dir> --target aeronet-fuzz-tests'.
add_custom_target(aeronet-fuzz-tests)

# aeronet_add_fuzz_test(<name> src1 [src2 ...] [LIBRARIES lib1 lib2 ...])
# Under ctest, the executable runs its FUZZ_TESTs in unit-test mode: their seeds, then random inputs for about a second
# each. Without a corpus database (~/.cache/fuzztest by default), ctest does not depend on earlier fuzzing sessions.
function(aeronet_add_fuzz_test name)
  AeronetAddExecutable(${name} ${ARGN})
  # The helpers shared by the fuzz tests (fuzz-router.hpp).
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  link_fuzztest(${name})
  add_dependencies(aeronet-fuzz-tests ${name})
  add_test(NAME ${name} COMMAND ${name} --corpus_database=)
  # FuzzTest only prints a message for a seed out of the domains of its FUZZ_TEST, which it skips.
  set_tests_properties(${name} PROPERTIES
    LABELS fuzz
    FAIL_REGULAR_EXPRESSION "Skipping WithSeeds"
    ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1 abort_on_error=1 print_stacktrace=1")
endfunction()

if(AERONET_ENABLE_HTTP2)
  aeronet_add_fuzz_test(http2-frame_fuzz http2/http2-frame_fuzz.cpp LIBRARIES aeronet_http2)
  # The HPACK model of the unit tests (aeronet/hpack-model.hpp) and nghttp2 are the oracles.
  aeronet_add_fuzz_test(hpack_fuzz http2/hpack_fuzz.cpp LIBRARIES aeronet_http2 aeronet_test_support
                        aeronet_nghttp2_hpack)
  aeronet_add_fuzz_test(http2-connection_fuzz http2/http2-connection_fuzz.cpp LIBRARIES aeronet_http2
                        aeronet_test_support)
  if(AERONET_ENABLE_HTTP_SERVER)
    # The server answers in memory, as in the Http2ProtocolHandler tests.
    aeronet_add_fuzz_test(http2-pipeline_fuzz http2/http2-pipeline_fuzz.cpp LIBRARIES aeronet_protocol_loopback)
    # The connections served in memory as by the event loop (ConnectionLoopback), whose first bytes select the protocol.
    aeronet_add_fuzz_test(h2c-prior-knowledge_fuzz http2/h2c-prior-knowledge_fuzz.cpp LIBRARIES aeronet_protocol_loopback)
    # The same requests, served in memory over HTTP/1.1 and over HTTP/2.
    aeronet_add_fuzz_test(protocol-parity_fuzz server/protocol-parity_fuzz.cpp LIBRARIES aeronet_protocol_loopback)
  endif()
endif()

aeronet_add_fuzz_test(text-kernels_fuzz tech/text-kernels_fuzz.cpp LIBRARIES aeronet_http aeronet_basic_test_support)
aeronet_add_fuzz_test(http1-request-head_fuzz http1/http1-request-head_fuzz.cpp
                      LIBRARIES aeronet_http aeronet_basic_test_support)

if(AERONET_ENABLE_HTTP_SERVER)
  aeronet_add_fuzz_test(multipart-form-data_fuzz server/multipart-form-data_fuzz.cpp LIBRARIES aeronet_server)
  aeronet_add_fuzz_test(static-file-range_fuzz server/static-file-range_fuzz.cpp
                        LIBRARIES aeronet_server aeronet_basic_test_support)
  if(AERONET_ENABLE_HTTP2)
    # The whole server, on simulated system calls.
    aeronet_add_fuzz_test(zerocopy_fuzz server/zerocopy_fuzz.cpp server/simulated-kernel.cpp LIBRARIES aeronet_server)
  endif()
endif()

if(AERONET_ENABLE_JWT)
  find_package(OpenSSL REQUIRED)
  aeronet_add_fuzz_test(jwt_fuzz jwt/jwt_fuzz.cpp LIBRARIES aeronet_jwt OpenSSL::Crypto)
  # The key generation of the unit tests (jwt-test-keys.hpp).
  target_include_directories(jwt_fuzz PRIVATE ${PROJECT_SOURCE_DIR}/aeronet/jwt/test)
endif()

if(AERONET_ENABLE_HTTP_CLIENT)
  aeronet_add_fuzz_test(http1-response-parser_fuzz http1/http1-response-parser_fuzz.cpp
                        LIBRARIES aeronet_client aeronet_test_support)
  aeronet_add_fuzz_test(proxy-tunnel_fuzz client/proxy-tunnel_fuzz.cpp LIBRARIES aeronet_client)
  aeronet_add_fuzz_test(cookie-jar_fuzz client/cookie-jar_fuzz.cpp LIBRARIES aeronet_client)
  # The requests of the client, parsed by the server.
  aeronet_add_fuzz_test(request-url_fuzz client/request-url_fuzz.cpp
                        LIBRARIES aeronet_client aeronet_http aeronet_basic_test_support)
  set(_http1_response_parser_fuzz_tests http1-response-parser_fuzz proxy-tunnel_fuzz)
  if(AERONET_ENABLE_HTTP_SERVER)
    # The server answers in memory (ConnectionLoopback), its responses parsed by the client.
    aeronet_add_fuzz_test(http1-pipeline_fuzz http1/http1-pipeline_fuzz.cpp
                          LIBRARIES aeronet_protocol_loopback aeronet_client)
    list(APPEND _http1_response_parser_fuzz_tests http1-pipeline_fuzz)
  endif()
  # Http1ResponseParser and the proxy tunnel are internal to the client library.
  foreach(_target IN LISTS _http1_response_parser_fuzz_tests)
    target_include_directories(${_target} PRIVATE ${PROJECT_SOURCE_DIR}/aeronet/client/src)
  endforeach()
endif()

if(AERONET_ENABLE_WEBSOCKET)
  aeronet_add_fuzz_test(websocket-frame_fuzz websocket/websocket-frame_fuzz.cpp LIBRARIES aeronet_websocket)
  aeronet_add_fuzz_test(websocket-handler_fuzz websocket/websocket-handler_fuzz.cpp LIBRARIES aeronet_websocket
                        aeronet_http)
  if(AERONET_ENABLE_ZLIB)
    aeronet_add_fuzz_test(websocket-deflate_fuzz websocket/websocket-deflate_fuzz.cpp LIBRARIES aeronet_websocket)
    aeronet_add_fuzz_test(websocket-handshake_fuzz websocket/websocket-handshake_fuzz.cpp
                          LIBRARIES aeronet_websocket aeronet_http aeronet_basic_test_support)
  endif()
endif()

if(AERONET_ENABLE_JS)
  # The pages are internal to the web library, with the nodes of their documents and the values of their scripts.
  foreach(_target IN ITEMS web-bindings_fuzz web-dom_fuzz web-url_fuzz)
    aeronet_add_fuzz_test(${_target} web/${_target}.cpp
                          LIBRARIES aeronet_web $<COMPILE_ONLY:qjs> $<COMPILE_ONLY:${AERONET_LEXBOR_TARGET}>)
    target_include_directories(${_target} PRIVATE ${PROJECT_SOURCE_DIR}/aeronet/web/src
                                                  ${PROJECT_SOURCE_DIR}/aeronet/html/src)
  endforeach()
endif()
