aux_source_directory(src AERONET_CLIENT_SRC_LIST)

if(NOT AERONET_ENABLE_HTTP2)
    list(REMOVE_ITEM AERONET_CLIENT_SRC_LIST src/http2-connection.cpp)
endif()

if(NOT AERONET_ENABLE_OPENSSL)
    list(REMOVE_ITEM AERONET_CLIENT_SRC_LIST src/http-client-tls-context.cpp)
endif()

if(NOT AERONET_ENABLE_GLAZE)
    list(REMOVE_ITEM AERONET_CLIENT_SRC_LIST src/client-config-loader.cpp)
endif()

if(NOT AERONET_ENABLE_WEBSOCKET)
    list(REMOVE_ITEM AERONET_CLIENT_SRC_LIST src/websocket-client.cpp)
endif()

AeronetAddProjectLibrary(aeronet_client
    ${AERONET_CLIENT_SRC_LIST}
)

# Reuse existing aeronet bricks: http (HttpResponse container, http types), sys (event loop,
# transports, TCP connector, socket ops), objects (http version, HashMap).
target_link_libraries(aeronet_client
    PUBLIC aeronet_http aeronet_sys aeronet_objects aeronet_version
)

# WebSocket client (WebSocketClient): the frame protocol and handshake helpers shared with the server. PUBLIC, as
# websocket-client.hpp exposes its configuration and handler.
if(AERONET_ENABLE_WEBSOCKET)
    target_link_libraries(aeronet_client PUBLIC aeronet_websocket)
endif()

# Native HTTP/2 client engine: the HTTP/2 protocol core (HPACK, frames, Http2Connection), shared with the server.
if(AERONET_ENABLE_HTTP2)
    target_link_libraries(aeronet_client PRIVATE aeronet_http2)
endif()

target_include_directories(aeronet_client
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(AERONET_ENABLE_OPENSSL)
    find_package(OpenSSL REQUIRED)
    target_link_libraries(aeronet_client PRIVATE OpenSSL::SSL OpenSSL::Crypto aeronet_tls)
    if(WIN32)
        # The default trust store is loaded from the Windows system certificate store (CertOpenSystemStoreW).
        target_link_libraries(aeronet_client PRIVATE crypt32)
    endif()
endif()

# --- Tests ---

if(AERONET_ENABLE_GLAZE)
    AeronetAddUnitTest(
        client-config-loader_test
        test/client-config-loader_test.cpp
        LIBRARIES
        aeronet_client
        aeronet_basic_test_support
    )
endif()

AeronetAddUnitTest(
    cookie-jar_test
    test/cookie-jar_test.cpp
    LIBRARIES
    aeronet_client
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    client-protocol_test
    test/client-protocol_test.cpp
    LIBRARIES
    aeronet_client
)

AeronetAddUnitTest(
    http-client-config_test
    test/http-client-config_test.cpp
    LIBRARIES
    aeronet_objects
    aeronet_client
)

if(AERONET_ENABLE_HTTP_SERVER)
    AeronetAddUnitTest(
        http-client-core_test
        test/http-client-core_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_test_support
    )
endif()

# The opening handshake of HttpClient::upgrade() and WebSocketClient, against scripted servers and proxies.
AeronetAddUnitTest(
    upgrade-handshake_test
    test/upgrade-handshake_test.cpp
    LIBRARIES
    aeronet_client
    aeronet_test_support
)

AeronetAddUnitTest(
    http-client-exception_test
    test/http-client-exception_test.cpp
    LIBRARIES
    aeronet_client
)

if(AERONET_ENABLE_HTTP_SERVER)
    # The address spaces of the requests of web pages (Local Network Access).
    AeronetAddUnitTest(
        http-client-address-space_test
        test/http-client-address-space_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_test_support
    )

    AeronetAddUnitTest(
        http-client-cookies_test
        test/http-client-cookies_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_test_support
    )
endif()

# Native HTTP/2 client engine: h2c prior knowledge over plain http, Auto/Http1_1/Http2 version modes,
# flow control both ways, pooling; plus ALPN negotiation over TLS when OpenSSL is enabled.
if(AERONET_ENABLE_HTTP_SERVER AND AERONET_ENABLE_HTTP2)
    AeronetAddUnitTest(
        http-client-http2-e2e_test
        test/http-client-http2-e2e_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_test_support
    )
endif()

if(AERONET_ENABLE_HTTP_SERVER AND AERONET_ENABLE_OPENSSL)
    AeronetAddUnitTest(
        http-client-tls-e2e_test
        test/http-client-tls-e2e_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_basic_test_support
    )
endif()

# WebSocket client end to end: against WebSocket endpoints of an aeronet server, and scripted raw servers.
if(AERONET_ENABLE_HTTP_SERVER AND AERONET_ENABLE_WEBSOCKET)
    AeronetAddUnitTest(
        websocket-client_test
        test/websocket-client_test.cpp
        LIBRARIES
        aeronet_client
        aeronet
        aeronet_test_support
    )
endif()

AeronetAddUnitTest(
    http-request_test
    test/http-request_test.cpp
    LIBRARIES
    aeronet_client
    aeronet_test_support
)

AeronetAddUnitTest(
    http1-response-parser_test
    test/http1-response-parser_test.cpp
    LIBRARIES
    aeronet_client
    aeronet_test_support
)

AeronetAddUnitTest(
    proxy-tunnel_test
    test/proxy-tunnel_test.cpp
    LIBRARIES
    aeronet_client
)

AeronetAddUnitTest(
    response-streamer_test
    test/response-streamer_test.cpp
    LIBRARIES
    aeronet_client
    aeronet_test_support
)

AeronetAddUnitTest(
    retry-config_test
    test/retry-config_test.cpp
    LIBRARIES
    aeronet_client
)

AeronetAddUnitTest(
    status-line_test
    test/status-line_test.cpp
    LIBRARIES
    aeronet_objects
)