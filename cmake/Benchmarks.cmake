# Benchmarks.cmake - encapsulates all benchmark-related build logic for aeronet.
option(AERONET_BENCH_ENABLE_OATPP "Fetch and build oatpp for comparative benchmarks" ON)
option(AERONET_BENCH_ENABLE_DROGON "Fetch and build drogon for comparative benchmarks" ON)
option(AERONET_BENCH_ENABLE_HTTPLIB "Fetch and build cpp-httplib for comparative benchmarks" ON)
option(AERONET_BENCH_ENABLE_PISTACHE "Build pistache benchmark server if pistache is found" ON)
option(AERONET_BENCH_ENABLE_CROW "Build Crow benchmark server (CrowCpp/Crow)" ON)
option(AERONET_BENCH_ENABLE_BEAST "Build Boost.Beast benchmark server" ON)

option(AERONET_BENCH_ENABLE_UWEBSOCKETS "Fetch and build uWebSockets for comparative WebSocket benchmarks" ON)

include(FetchContent)

# Google Benchmark
if(NOT TARGET benchmark)
  FetchContent_Declare(
    google_benchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
    URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(google_benchmark)
endif()

# Optional comparative libs
if(AERONET_BENCH_ENABLE_OATPP)
  FetchContent_Declare(
    oatpp
    URL https://github.com/oatpp/oatpp/archive/refs/tags/1.3.1.tar.gz
    URL_HASH SHA256=9dd31f005ab0b3e8895a478d750d7dbce99e42750a147a3c42a9daecbddedd64
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  set(OATPP_INSTALL OFF CACHE BOOL "" FORCE)
  set(OATPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(OATPP_LINK_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(OATPP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  # oatpp 1.3.1 requires a CMake version older than 3.5, whose compatibility CMake 4 removed.
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
  FetchContent_MakeAvailable(oatpp)
  unset(CMAKE_POLICY_VERSION_MINIMUM)
endif()

if(AERONET_BENCH_ENABLE_DROGON)
  FetchContent_Declare(
    drogon
    GIT_REPOSITORY https://github.com/drogonframework/drogon.git
    GIT_TAG v1.9.14
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
    # Ensure the 'trantor' submodule is fetched so add_subdirectory(trantor) succeeds
    GIT_SUBMODULES "trantor"
    GIT_SUBMODULES_RECURSE TRUE
  )
  set(BUILD_CTL OFF CACHE BOOL "" FORCE)
  set(BUILD_ORM OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

  # Drogon defaults to a shared lib, which can't link the non-PIC static zlib.
  set(_aeronet_saved_bsl "${BUILD_SHARED_LIBS}")
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
  FetchContent_MakeAvailable(drogon)
  unset(CMAKE_POLICY_VERSION_MINIMUM)
  set(BUILD_SHARED_LIBS "${_aeronet_saved_bsl}" CACHE BOOL "" FORCE)
endif()

if(AERONET_BENCH_ENABLE_HTTPLIB)
  FetchContent_Declare(
    cpp_httplib
    URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.63.0.tar.gz
    URL_HASH SHA256=44ab42e16926e95f7641d286bc90d739ab1c16886114d7cc5bc7a9f905c5edf8
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_MakeAvailable(cpp_httplib)
endif()

if(AERONET_BENCH_ENABLE_UWEBSOCKETS)
  FetchContent_Declare(
    uwebsockets
    GIT_REPOSITORY https://github.com/uNetworking/uWebSockets.git
    GIT_TAG        v20.81.0
    GIT_SHALLOW    TRUE
  )
  FetchContent_Declare(
    usockets
    GIT_REPOSITORY https://github.com/uNetworking/uSockets.git
    GIT_TAG        v0.8.8
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(uwebsockets usockets)
endif()

# Resolve benchmark root (directory containing benchmark sources)
# We anchor paths on CMAKE_SOURCE_DIR to avoid accidental truncation when this
# file is included from the top-level (CMAKE_CURRENT_SOURCE_DIR would already
# be the project root, so using "../benchmarks" wrongly escaped the project root
# producing /path/to/..../benchmarks without the aeronet segment).
set(AERONET_BENCH_ROOT "${CMAKE_SOURCE_DIR}/benchmarks")

if(NOT EXISTS "${AERONET_BENCH_ROOT}")
  message(FATAL_ERROR "[aeronet][bench] Benchmark root directory not found at ${AERONET_BENCH_ROOT}")
endif()

# Internal microbenchmarks
## Internal microbenchmarks: build each source as its own executable
# Keep individual files separate because each defines its own benchmark main.
# If you add more files here, add a corresponding AeronetAddProjectBenchmark call.

set(AERONET_BENCH_INTERNAL_DECIMAL_WRITER ${AERONET_BENCH_ROOT}/internal/decimal-writer_bench.cpp)
set(AERONET_BENCH_INTERNAL_INIT_TRY_SET_HEAD ${AERONET_BENCH_ROOT}/internal/init-try-set-head_bench.cpp)
set(AERONET_BENCH_INTERNAL_HTTP_MESSAGE_HEADER_SEARCH ${AERONET_BENCH_ROOT}/internal/http-message-header-search_bench.cpp)
set(AERONET_BENCH_INTERNAL_HTTP_RESPONSE_PAYLOAD ${AERONET_BENCH_ROOT}/internal/http-response-payload_bench.cpp)
set(AERONET_BENCH_INTERNAL_HTTP_MESSAGE_CONSTRUCT ${AERONET_BENCH_ROOT}/internal/http-message-construct_bench.cpp)
set(AERONET_BENCH_INTERNAL_KEEP_ALIVE_DEADLINE_QUEUE ${AERONET_BENCH_ROOT}/internal/keep-alive-deadline-queue_bench.cpp)
if(AERONET_ENABLE_HTTP_SERVER)
  set(AERONET_BENCH_INTERNAL_REQUEST_PARSE ${AERONET_BENCH_ROOT}/internal/request-parse_bench.cpp)
  set(AERONET_BENCH_INTERNAL_HTTP1_PIPELINE ${AERONET_BENCH_ROOT}/internal/http1-pipeline_bench.cpp)
  set(AERONET_BENCH_INTERNAL_FILE_RESPONSE ${AERONET_BENCH_ROOT}/internal/file-response_bench.cpp)
  set(AERONET_BENCH_INTERNAL_RATE_LIMIT ${AERONET_BENCH_ROOT}/internal/rate-limit_bench.cpp)
endif()
set(AERONET_BENCH_INTERNAL_ROUTER ${AERONET_BENCH_ROOT}/internal/router_bench.cpp)
set(AERONET_BENCH_INTERNAL_CHUNK_SIZE_LINE ${AERONET_BENCH_ROOT}/internal/chunk-size-line_bench.cpp)
set(AERONET_BENCH_INTERNAL_SEARCH_CRLF ${AERONET_BENCH_ROOT}/internal/search-crlf_bench.cpp)
set(AERONET_BENCH_INTERNAL_STRING_EQUAL ${AERONET_BENCH_ROOT}/internal/string-equal-ignore-case_bench.cpp)
set(AERONET_BENCH_INTERNAL_ACCEPT_ENCODING ${AERONET_BENCH_ROOT}/internal/accept-encoding-negotiation_bench.cpp)
set(AERONET_BENCH_INTERNAL_MEMORY_UTILS ${AERONET_BENCH_ROOT}/internal/memory-utils_bench.cpp)
set(AERONET_BENCH_INTERNAL_RAW_BYTES_GROWTH ${AERONET_BENCH_ROOT}/internal/raw-bytes-growth_bench.cpp)
set(AERONET_BENCH_INTERNAL_DATE_HEADER_CACHE ${AERONET_BENCH_ROOT}/internal/date-header-cache_bench.cpp)
set(AERONET_BENCH_INTERNAL_RESERVED_HEADER_CHECK ${AERONET_BENCH_ROOT}/internal/reserved-header-check_bench.cpp)
set(AERONET_BENCH_INTERNAL_URI_HOST ${AERONET_BENCH_ROOT}/internal/uri-host_bench.cpp)
set(AERONET_BENCH_INTERNAL_ZEROCOPY ${AERONET_BENCH_ROOT}/internal/zerocopy_bench.cpp)
set(AERONET_BENCH_INTERNAL_TRANSPORT_DISPATCH ${AERONET_BENCH_ROOT}/internal/transport-dispatch_bench.cpp)

include(CheckIPOSupported)

check_ipo_supported(RESULT result OUTPUT output LANGUAGES CXX)
if(result)
  set(AERONET_IPO_SUPPORTED TRUE)
else()
  set(AERONET_IPO_SUPPORTED FALSE)
  message(WARNING "IPO is not supported: ${output}")
endif()

# Helper to create a benchmark executable with common properties.
# Usage: AeronetAddProjectBenchmark(<target> <sources...> [LIBRARIES <libs...>] [NO_WARNINGS_AS_ERRORS])
#
# By default the benchmark links the umbrella `aeronet` library plus `aeronet_test_support`. Benchmarks that
# only exercise a lower layer (e.g. header-only `tech` utilities) should pass an explicit, minimal LIBRARIES
# list (e.g. `LIBRARIES aeronet_tech`): this avoids pulling in (and linking against) the entire library, which
# noticeably speeds up their build/link.
# NO_WARNINGS_AS_ERRORS: for benchmarks compiling third-party framework code (see AeronetAddExternalExecutable).
function(AeronetAddProjectBenchmark target)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "NO_WARNINGS_AS_ERRORS" "" "LIBRARIES")
  set(sources ${ARG_UNPARSED_ARGUMENTS})
  if(NOT sources)
    message(FATAL_ERROR "AeronetAddProjectBenchmark requires at least target and one source")
  endif()

  # Create the executable using the project's helper macro
  if(ARG_NO_WARNINGS_AS_ERRORS)
    AeronetAddExternalExecutable(${target} ${sources})
  else()
    AeronetAddProjectExecutable(${target} ${sources})
  endif()
  if(ARG_LIBRARIES)
    target_link_libraries(${target} PRIVATE ${ARG_LIBRARIES} benchmark::benchmark)
  else()
    target_link_libraries(${target} PRIVATE aeronet aeronet_test_support benchmark::benchmark)
  endif()
  set_target_properties(${target} PROPERTIES FOLDER "benchmarks")

  # Enable LTO/IPO if available and in Release builds
  if(AERONET_IPO_SUPPORTED AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    message(STATUS "Activate LTO for ${target}")
  endif()
endfunction()

AeronetAddProjectBenchmark(aeronet-bench-internal-decimal-writer ${AERONET_BENCH_INTERNAL_DECIMAL_WRITER}
                           LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-decimal-writer PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-init-try-set-head ${AERONET_BENCH_INTERNAL_INIT_TRY_SET_HEAD}
                           LIBRARIES aeronet_http)
set_target_properties(aeronet-bench-internal-init-try-set-head PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-http-message-header-search
                           ${AERONET_BENCH_INTERNAL_HTTP_MESSAGE_HEADER_SEARCH} LIBRARIES aeronet_http)
set_target_properties(aeronet-bench-internal-http-message-header-search PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-http-response-payload ${AERONET_BENCH_INTERNAL_HTTP_RESPONSE_PAYLOAD}
                           LIBRARIES aeronet_http)
set_target_properties(aeronet-bench-internal-http-response-payload PROPERTIES FOLDER "benchmarks/internal")

if(AERONET_ENABLE_PROTOBUF)
  AeronetAddProjectBenchmark(aeronet-bench-internal-protobuf-body ${AERONET_BENCH_ROOT}/internal/protobuf-body_bench.cpp
                             LIBRARIES aeronet_http aeronet_test_protos)
  set_target_properties(aeronet-bench-internal-protobuf-body PROPERTIES FOLDER "benchmarks/internal")
endif()

if(AERONET_ENABLE_HTML)
  AeronetAddProjectBenchmark(aeronet-bench-internal-html-document ${AERONET_BENCH_ROOT}/internal/html-document_bench.cpp
                             LIBRARIES aeronet_html)
  set_target_properties(aeronet-bench-internal-html-document PROPERTIES FOLDER "benchmarks/internal")
endif()

if(AERONET_ENABLE_JS)
  # The internal classes of aeronet_web, whose headers include quickjs.h and lexbor (compiled with, not linked: the
  # code of both is in the aeronet libraries).
  AeronetAddProjectBenchmark(aeronet-bench-internal-web-page ${AERONET_BENCH_ROOT}/internal/web-page_bench.cpp
                             LIBRARIES aeronet_web $<COMPILE_ONLY:qjs> $<COMPILE_ONLY:${AERONET_LEXBOR_TARGET}>)
  target_include_directories(aeronet-bench-internal-web-page PRIVATE
                             ${PROJECT_SOURCE_DIR}/aeronet/web/src ${PROJECT_SOURCE_DIR}/aeronet/html/src)
  set_target_properties(aeronet-bench-internal-web-page PROPERTIES FOLDER "benchmarks/internal")
endif()

AeronetAddProjectBenchmark(aeronet-bench-internal-http-message-construct ${AERONET_BENCH_INTERNAL_HTTP_MESSAGE_CONSTRUCT}
                           LIBRARIES aeronet_http)
if(AERONET_ENABLE_HTTP_CLIENT)
  target_link_libraries(aeronet-bench-internal-http-message-construct PRIVATE aeronet_client)
endif()
set_target_properties(aeronet-bench-internal-http-message-construct PROPERTIES FOLDER "benchmarks/internal")

if(AERONET_ENABLE_HTTP_SERVER)
  AeronetAddProjectBenchmark(aeronet-bench-internal-keep-alive-deadline-queue ${AERONET_BENCH_INTERNAL_KEEP_ALIVE_DEADLINE_QUEUE})
  set_target_properties(aeronet-bench-internal-keep-alive-deadline-queue PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-request-parse ${AERONET_BENCH_INTERNAL_REQUEST_PARSE})
  set_target_properties(aeronet-bench-internal-request-parse PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-http1-pipeline ${AERONET_BENCH_INTERNAL_HTTP1_PIPELINE})
  set_target_properties(aeronet-bench-internal-http1-pipeline PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-file-response ${AERONET_BENCH_INTERNAL_FILE_RESPONSE})
  set_target_properties(aeronet-bench-internal-file-response PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-rate-limit ${AERONET_BENCH_INTERNAL_RATE_LIMIT} LIBRARIES aeronet_server)
  set_target_properties(aeronet-bench-internal-rate-limit PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-router ${AERONET_BENCH_INTERNAL_ROUTER})
  set_target_properties(aeronet-bench-internal-router PROPERTIES FOLDER "benchmarks/internal")
endif()

AeronetAddProjectBenchmark(aeronet-bench-internal-chunk-size-line ${AERONET_BENCH_INTERNAL_CHUNK_SIZE_LINE} LIBRARIES aeronet_objects)
set_target_properties(aeronet-bench-internal-chunk-size-line PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-search-crlf ${AERONET_BENCH_INTERNAL_SEARCH_CRLF} LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-search-crlf PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-timestring ${AERONET_BENCH_ROOT}/internal/timestring_bench.cpp
                           LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-timestring PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-log ${AERONET_BENCH_ROOT}/internal/log_bench.cpp LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-log PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-format-lite ${AERONET_BENCH_ROOT}/internal/format-lite_bench.cpp
                           LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-format-lite PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-string-equal-ignore-case ${AERONET_BENCH_INTERNAL_STRING_EQUAL} LIBRARIES aeronet_objects)
set_target_properties(aeronet-bench-internal-string-equal-ignore-case PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-accept-encoding-negotiation ${AERONET_BENCH_INTERNAL_ACCEPT_ENCODING}
                           LIBRARIES aeronet_objects)
set_target_properties(aeronet-bench-internal-accept-encoding-negotiation PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-memory-utils ${AERONET_BENCH_INTERNAL_MEMORY_UTILS} LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-memory-utils PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-raw-bytes-growth ${AERONET_BENCH_INTERNAL_RAW_BYTES_GROWTH}
                           LIBRARIES aeronet_tech)
set_target_properties(aeronet-bench-internal-raw-bytes-growth PROPERTIES FOLDER "benchmarks/internal")

if(AERONET_ENABLE_HTTP_SERVER)
  AeronetAddProjectBenchmark(aeronet-bench-internal-date-header-cache ${AERONET_BENCH_INTERNAL_DATE_HEADER_CACHE}
                            LIBRARIES aeronet_server)
  set_target_properties(aeronet-bench-internal-date-header-cache PROPERTIES FOLDER "benchmarks/internal")
endif()

AeronetAddProjectBenchmark(aeronet-bench-internal-reserved-header-check ${AERONET_BENCH_INTERNAL_RESERVED_HEADER_CHECK} LIBRARIES aeronet_objects)
set_target_properties(aeronet-bench-internal-reserved-header-check PROPERTIES FOLDER "benchmarks/internal")

AeronetAddProjectBenchmark(aeronet-bench-internal-uri-host ${AERONET_BENCH_INTERNAL_URI_HOST} LIBRARIES aeronet_objects)
set_target_properties(aeronet-bench-internal-uri-host PROPERTIES FOLDER "benchmarks/internal")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND AERONET_ENABLE_HTTP_SERVER)
  AeronetAddProjectBenchmark(aeronet-bench-internal-zerocopy ${AERONET_BENCH_INTERNAL_ZEROCOPY}
                             LIBRARIES aeronet_server aeronet_test_support)
  set_target_properties(aeronet-bench-internal-zerocopy PROPERTIES FOLDER "benchmarks/internal")
endif()

AeronetAddProjectBenchmark(aeronet-bench-internal-transport-dispatch ${AERONET_BENCH_INTERNAL_TRANSPORT_DISPATCH}
                           LIBRARIES aeronet_sys)
if(AERONET_ENABLE_OPENSSL)
  target_link_libraries(aeronet-bench-internal-transport-dispatch PRIVATE aeronet_tls)
endif()
set_target_properties(aeronet-bench-internal-transport-dispatch PROPERTIES FOLDER "benchmarks/internal")

# DogStatsD exports over a Unix datagram socket, Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(AERONET_BENCH_INTERNAL_TELEMETRY ${AERONET_BENCH_ROOT}/internal/telemetry_bench.cpp)
  AeronetAddProjectBenchmark(aeronet-bench-internal-telemetry ${AERONET_BENCH_INTERNAL_TELEMETRY}
                             LIBRARIES aeronet_objects)
  set_target_properties(aeronet-bench-internal-telemetry PROPERTIES FOLDER "benchmarks/internal")
endif()

# Spans exported to an aeronet server; allocations counted by interposing glibc's malloc.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND AERONET_ENABLE_HTTP_SERVER AND AERONET_ENABLE_OPENTELEMETRY)
  set(AERONET_BENCH_INTERNAL_TRACING_SPAN ${AERONET_BENCH_ROOT}/internal/tracing-span_bench.cpp)
  AeronetAddProjectBenchmark(aeronet-bench-internal-tracing-span ${AERONET_BENCH_INTERNAL_TRACING_SPAN}
                             LIBRARIES aeronet_server)
  set_target_properties(aeronet-bench-internal-tracing-span PROPERTIES FOLDER "benchmarks/internal")
endif()

if(AERONET_ENABLE_HTTP_SERVER AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(AERONET_BENCH_INTERNAL_EVENT_LOOP_POLL_TIMEOUT ${AERONET_BENCH_ROOT}/internal/event-loop-poll-timeout_bench.cpp)
  AeronetAddProjectBenchmark(aeronet-bench-internal-event-loop-poll-timeout ${AERONET_BENCH_INTERNAL_EVENT_LOOP_POLL_TIMEOUT})
  set_target_properties(aeronet-bench-internal-event-loop-poll-timeout PROPERTIES FOLDER "benchmarks/internal")
endif()

# HTTP client micro-benchmarks (guarded by the HTTP-client feature flag). The response parser lives in the
# client module's private src/, so link aeronet_client and add that directory to the include path.
if(AERONET_ENABLE_HTTP_CLIENT)
  set(AERONET_BENCH_INTERNAL_HTTP1_RESPONSE_PARSE ${AERONET_BENCH_ROOT}/internal/http1-response-parse_bench.cpp)
  AeronetAddProjectBenchmark(aeronet-bench-internal-http1-response-parse ${AERONET_BENCH_INTERNAL_HTTP1_RESPONSE_PARSE} LIBRARIES aeronet_client)
  target_include_directories(aeronet-bench-internal-http1-response-parse PRIVATE ${CMAKE_SOURCE_DIR}/aeronet/client/src)
  set_target_properties(aeronet-bench-internal-http1-response-parse PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-cookie-jar ${AERONET_BENCH_ROOT}/internal/cookie-jar_bench.cpp
                             LIBRARIES aeronet_client)
  set_target_properties(aeronet-bench-internal-cookie-jar PROPERTIES FOLDER "benchmarks/internal")

  set(AERONET_BENCH_INTERNAL_RESPONSE_STREAMER ${AERONET_BENCH_ROOT}/internal/response-streamer_bench.cpp)
  AeronetAddProjectBenchmark(aeronet-bench-internal-response-streamer ${AERONET_BENCH_INTERNAL_RESPONSE_STREAMER}
                             LIBRARIES aeronet_client aeronet_test_support)
  set_target_properties(aeronet-bench-internal-response-streamer PROPERTIES FOLDER "benchmarks/internal")
endif()

# HTTP/2 micro-benchmarks (guarded by HTTP/2 feature flag)
if(AERONET_ENABLE_HTTP2)
  set(AERONET_BENCH_INTERNAL_HPACK ${AERONET_BENCH_ROOT}/internal/hpack_bench.cpp)
  set(AERONET_BENCH_INTERNAL_H2_FRAME ${AERONET_BENCH_ROOT}/internal/http2-frame_bench.cpp)
  set(AERONET_BENCH_INTERNAL_H2_FLOW ${AERONET_BENCH_ROOT}/internal/http2-flow-control_bench.cpp)

  AeronetAddProjectBenchmark(aeronet-bench-internal-hpack ${AERONET_BENCH_INTERNAL_HPACK}
                             LIBRARIES aeronet_http2)
  set_target_properties(aeronet-bench-internal-hpack PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-http2-frame ${AERONET_BENCH_INTERNAL_H2_FRAME}
                             LIBRARIES aeronet_http2)
  set_target_properties(aeronet-bench-internal-http2-frame PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-http2-flow-control ${AERONET_BENCH_INTERNAL_H2_FLOW}
                            LIBRARIES aeronet_http2)
  set_target_properties(aeronet-bench-internal-http2-flow-control PROPERTIES FOLDER "benchmarks/internal")

  # The server side of the streams (Http2ProtocolHandler), built with the HTTP server only.
  if(AERONET_ENABLE_HTTP_SERVER)
    set(AERONET_BENCH_INTERNAL_H2_REQUEST ${AERONET_BENCH_ROOT}/internal/http2-request_bench.cpp)
    AeronetAddProjectBenchmark(aeronet-bench-internal-http2-request ${AERONET_BENCH_INTERNAL_H2_REQUEST}
                               LIBRARIES aeronet_server)
    set_target_properties(aeronet-bench-internal-http2-request PROPERTIES FOLDER "benchmarks/internal")
  endif()
endif()

# WebSocket micro-benchmarks (guarded by WebSocket feature flag)
if(AERONET_ENABLE_WEBSOCKET)
  set(AERONET_BENCH_INTERNAL_WS_MASK ${AERONET_BENCH_ROOT}/internal/websocket-mask_bench.cpp)
  set(AERONET_BENCH_INTERNAL_WS_UTF8 ${AERONET_BENCH_ROOT}/internal/websocket-utf8_bench.cpp)

  AeronetAddProjectBenchmark(aeronet-bench-internal-websocket-mask ${AERONET_BENCH_INTERNAL_WS_MASK}
                             LIBRARIES aeronet_websocket aeronet_tech)
  set_target_properties(aeronet-bench-internal-websocket-mask PROPERTIES FOLDER "benchmarks/internal")

  AeronetAddProjectBenchmark(aeronet-bench-internal-websocket-utf8 ${AERONET_BENCH_INTERNAL_WS_UTF8}
                             LIBRARIES aeronet_websocket aeronet_tech)
  set_target_properties(aeronet-bench-internal-websocket-utf8 PROPERTIES FOLDER "benchmarks/internal")

  # WebSocketClient against a loopback server thread streaming frames (Linux sockets).
  if(AERONET_ENABLE_HTTP_CLIENT AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    AeronetAddProjectBenchmark(aeronet-bench-internal-websocket-client
                               ${AERONET_BENCH_ROOT}/internal/websocket-client_bench.cpp LIBRARIES aeronet_client)
    set_target_properties(aeronet-bench-internal-websocket-client PROPERTIES FOLDER "benchmarks/internal")
  endif()
endif()

if(AERONET_ENABLE_HTTP_SERVER)
  # Throughput benchmark (simple skeleton; not using Google Benchmark intentionally)
  AeronetAddProjectBenchmark(aeronet-bench-throughput ${AERONET_BENCH_ROOT}/e2e/bench_throughput_local.cpp)

  # Comparative framework benchmark (aeronet vs optional drogon/oatpp)
  set(AERONET_BENCH_FRAMEWORKS_SOURCES ${AERONET_BENCH_ROOT}/frameworks/bench_frameworks_basic.cpp)
  # The competitor frameworks' headers emit warnings we cannot fix.
  set(_AERONET_BENCH_FRAMEWORKS_OPTIONS "")
  if(AERONET_BENCH_ENABLE_HTTPLIB OR AERONET_BENCH_ENABLE_DROGON OR AERONET_BENCH_ENABLE_OATPP)
    set(_AERONET_BENCH_FRAMEWORKS_OPTIONS NO_WARNINGS_AS_ERRORS)
  endif()
  AeronetAddProjectBenchmark(aeronet-bench-frameworks ${AERONET_BENCH_FRAMEWORKS_SOURCES} ${_AERONET_BENCH_FRAMEWORKS_OPTIONS})
  target_include_directories(aeronet-bench-frameworks PRIVATE ${CMAKE_SOURCE_DIR}/tests)

  if(AERONET_BENCH_ENABLE_HTTPLIB AND DEFINED cpp_httplib_SOURCE_DIR)
    target_include_directories(aeronet-bench-frameworks PRIVATE ${cpp_httplib_SOURCE_DIR})
    target_compile_definitions(aeronet-bench-frameworks PRIVATE AERONET_BENCH_ENABLE_HTTPLIB)
  endif()

  if(AERONET_BENCH_ENABLE_DROGON AND TARGET drogon)
    message(STATUS "[aeronet][bench] Including drogon in framework benchmarks")
    target_link_libraries(aeronet-bench-frameworks PRIVATE drogon)
    target_compile_definitions(aeronet-bench-frameworks PRIVATE AERONET_BENCH_ENABLE_DROGON)
  endif()

  if(AERONET_BENCH_ENABLE_OATPP)
    # Support either plain 'oatpp' or namespace target 'oatpp::oatpp' depending on version.
    set(_AERONET_OATPP_TARGET "")
    if(TARGET oatpp::oatpp)
      set(_AERONET_OATPP_TARGET oatpp::oatpp)
    elseif(TARGET oatpp)
      set(_AERONET_OATPP_TARGET oatpp)
    endif()
    if(_AERONET_OATPP_TARGET)
      message(STATUS "[aeronet][bench] Including oatpp in framework benchmarks using target '${_AERONET_OATPP_TARGET}'")
      target_link_libraries(aeronet-bench-frameworks PRIVATE ${_AERONET_OATPP_TARGET})
      target_compile_definitions(aeronet-bench-frameworks PRIVATE AERONET_BENCH_ENABLE_OATPP)
      # Some releases may not export the 'src' directory as an include path; add it if available.
      if(DEFINED oatpp_SOURCE_DIR AND EXISTS "${oatpp_SOURCE_DIR}/src/oatpp/web/server/HttpRouter.hpp")
        target_include_directories(aeronet-bench-frameworks PRIVATE ${oatpp_SOURCE_DIR}/src)
      endif()
    else()
      message(WARNING "[aeronet][bench] Oatpp target not found after FetchContent; Oatpp benchmarks disabled")
    endif()
  endif()
  set_target_properties(aeronet-bench-frameworks PROPERTIES FOLDER "benchmarks")
endif()


# Convenience run targets
set(_AERONET_BENCH_DEPS
  aeronet-bench-internal-request-parse
  aeronet-bench-internal-string-equal-ignore-case
  aeronet-bench-internal-router
)
set(_AERONET_BENCH_CMDS
  COMMAND aeronet-bench-internal-request-parse --benchmark_report_aggregates_only=true
  COMMAND aeronet-bench-internal-string-equal-ignore-case --benchmark_report_aggregates_only=true
  COMMAND aeronet-bench-internal-router --benchmark_report_aggregates_only=true
)
if(TARGET aeronet-bench-internal-event-loop-poll-timeout)
  list(APPEND _AERONET_BENCH_DEPS
    aeronet-bench-internal-event-loop-poll-timeout
  )
  list(APPEND _AERONET_BENCH_CMDS
    COMMAND aeronet-bench-internal-event-loop-poll-timeout --benchmark_report_aggregates_only=true
  )
endif()
if(AERONET_ENABLE_HTTP2)
  list(APPEND _AERONET_BENCH_DEPS
    aeronet-bench-internal-hpack
    aeronet-bench-internal-http2-frame
    aeronet-bench-internal-http2-flow-control
  )
  list(APPEND _AERONET_BENCH_CMDS
    COMMAND aeronet-bench-internal-hpack --benchmark_report_aggregates_only=true
    COMMAND aeronet-bench-internal-http2-frame --benchmark_report_aggregates_only=true
    COMMAND aeronet-bench-internal-http2-flow-control --benchmark_report_aggregates_only=true
  )
endif()
if(TARGET aeronet-bench-internal-http2-request)
  list(APPEND _AERONET_BENCH_DEPS
    aeronet-bench-internal-http2-request
  )
  list(APPEND _AERONET_BENCH_CMDS
    COMMAND aeronet-bench-internal-http2-request --benchmark_report_aggregates_only=true
  )
endif()
add_custom_target(run-aeronet-bench
  ${_AERONET_BENCH_CMDS}
  DEPENDS ${_AERONET_BENCH_DEPS}
  COMMENT "Running aeronet internal microbenchmarks")

if(TARGET aeronet-bench-throughput)
  add_custom_target(run-aeronet-bench-throughput
    COMMAND aeronet-bench-throughput
    DEPENDS aeronet-bench-throughput
    COMMENT "Running aeronet throughput skeleton benchmark")
endif()

## (Removed) run-aeronet-bench-frameworks convenience target after converting to Google Benchmark.

# JSON output helper for Google Benchmark (writes a JSON file under build dir)
add_custom_target(run-aeronet-bench-json
  COMMAND aeronet-bench-internal-request-parse --benchmark_format=json > aeronet-benchmarks.json
  DEPENDS aeronet-bench-internal-request-parse
  COMMENT "Running aeronet benchmarks (JSON output -> aeronet-benchmarks.json)")

# Scripted server benchmarks (wrk-based external load testing)
# These are standalone HTTP servers meant to be tested with wrk/lua scripts
if(AERONET_ENABLE_HTTP_SERVER)
  add_subdirectory(${AERONET_BENCH_ROOT}/scripted-servers ${CMAKE_BINARY_DIR}/benchmarks/scripted-servers)
endif()

# Scripted client benchmarks (aeronet HttpClient vs libcurl/drogon/beast against an over-provisioned server).
# Added after scripted-servers so the beast driver can reuse the Boost include dirs it resolves. Built
# whenever the HTTP client is enabled; the comparison is only meaningful (and LTO-tuned) in Release.
if(AERONET_ENABLE_HTTP_CLIENT)
  add_subdirectory(${AERONET_BENCH_ROOT}/scripted-clients ${CMAKE_BINARY_DIR}/benchmarks/scripted-clients)
endif()
