# aeronet_http_test(<name> [extra sources...] [SHARDS <n>]): SHARDS splits the run of a slow executable in <n> tests.
function(aeronet_http_test NAME)
	cmake_parse_arguments(PARSE_ARGV 1 ARG "" "SHARDS" "")
	set(TGT ${NAME}_test)
	AeronetAddProjectExecutable(${TGT} ${TGT}.cpp ${ARG_UNPARSED_ARGUMENTS})
	target_link_libraries(${TGT} PRIVATE aeronet aeronet_test_support GTest::gmock_main)
	_aeronet_reuse_test_pch(${TGT})
	if(ARG_SHARDS)
		_aeronet_add_sharded_test(${TGT} ${ARG_SHARDS})
	else()
		add_test(NAME ${TGT} COMMAND ${TGT})
		_aeronet_inject_dll_path(${TGT})
	endif()
endfunction()

# Its tests driven by Linux syscall overrides are compiled on Linux only.
aeronet_http_test(http-additional)
# Not an executable of its own: in static builds, each test executable embeds a copy of the aeronet libraries.
if(AERONET_ENABLE_PROTOBUF AND AERONET_ENABLE_HTTP_CLIENT)
	target_sources(http-additional_test PRIVATE http-protobuf-integration_test.cpp)
	target_link_libraries(http-additional_test PRIVATE aeronet_client aeronet_test_protos)
endif()

# These integration tests use POSIX syscall overrides (dlsym/RTLD_NEXT): those that are Linux-specific (epoll, the
# connection in progress to a full accept queue) are compiled on Linux only. The CONNECT tunnels also run on kqueue,
# which reports the read and write events of a socket on their own.
if(NOT WIN32)
  aeronet_http_test(http-connect SHARDS 4)
endif()

# These integration tests use Linux-specific syscall overrides (epoll, sendfile/pread,
# /proc/self/fd, MSG_PEEK|MSG_DONTWAIT) or dlsym/RTLD_NEXT.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  aeronet_http_test(http-errors)
  # An executable of its own: the event loop of the shared server of another one would take its allocation failures.
  aeronet_http_test(allocation-failures)
endif()

# Compression tests
if(AERONET_ENABLE_ZLIB OR AERONET_ENABLE_ZSTD OR AERONET_ENABLE_BROTLI)
  aeronet_http_test(http-compression)
endif()
if(AERONET_ENABLE_ASYNC_HANDLERS)
  aeronet_http_test(http-async SHARDS 4)
endif()
aeronet_http_test(http-core SHARDS 4)
aeronet_http_test(http-zerocopy)
aeronet_http_test(http-backpressure SHARDS 4)
aeronet_http_test(http-request-decompression)
aeronet_http_test(http-routing)
# With the half-closed CONNECT tunnels and the connections that are not read, whose events differ on each platform.
aeronet_http_test(http-server-lifecycle http-connect-half-close_test.cpp http-paused-input_test.cpp)

# TLS tests only compiled when OpenSSL support is enabled in the library build.
if (AERONET_ENABLE_OPENSSL)
	aeronet_http_test(http-tls-handshake http-tls-openssl-fault-injection.cpp)
	aeronet_http_test(http-tls-io)
	if(AERONET_ENABLE_HTTP2)
		aeronet_http_test(http2-connect)
	endif()
endif()

if(AERONET_ENABLE_HTTP2)
	aeronet_http_test(http2-core SHARDS 4)
endif()
aeronet_http_test(multi-http-server)
if(AERONET_ENABLE_TEST_HOOKS)
	aeronet_http_test(network-fault-injection)
endif()

# Integration tests that drive the server through the aeronet HttpClient.
if(AERONET_ENABLE_HTTP_CLIENT)
	aeronet_http_test(http-client-integration)
	target_link_libraries(http-client-integration_test PRIVATE aeronet_client)
	# The request pipeline scenarios run over HTTP/1.1 and over cleartext HTTP/2.
	if(AERONET_ENABLE_HTTP2)
		aeronet_http_test(http-protocol-parity)
		target_link_libraries(http-protocol-parity_test PRIVATE aeronet_client)
	endif()
endif()

if (AERONET_ENABLE_WEBSOCKET)
	aeronet_http_test(websocket-integration)
endif()

if(AERONET_ENABLE_OPENTELEMETRY)
	aeronet_http_test(opentelemetry-e2e)
	# The test decodes the exported OTLP payloads with the generated protobuf classes. The proto target also defines
	# the OPENTELEMETRY_PROTO_API macro used by their headers.
	target_link_libraries(opentelemetry-e2e_test PRIVATE ${AERONET_OPENTELEMETRY_PROTO_TARGET})
endif()

# Tests between two hosts of a local network.
if(AERONET_BUILD_LAN_TESTS)
	add_subdirectory(lan)
endif()