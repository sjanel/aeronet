aux_source_directory(src AERONET_SYS_SRC_LIST)

# Remove zerocopy source file if not on Linux
if(NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    list(REMOVE_ITEM AERONET_SYS_SRC_LIST src/sigpipe-blocker.cpp)
    list(REMOVE_ITEM AERONET_SYS_SRC_LIST src/zerocopy.cpp)
else()
    # It includes linux/tcp.h, which conflicts with the netinet/tcp.h of other sources.
    set_source_files_properties(src/zerocopy.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
endif()

# The backend of EventLoop on Windows
if(NOT WIN32)
    list(REMOVE_ITEM AERONET_SYS_SRC_LIST src/afd-poller.cpp)
endif()

AeronetAddProjectLibrary(aeronet_sys
    ${AERONET_SYS_SRC_LIST}
)

target_link_libraries(aeronet_sys
    PUBLIC aeronet_tech
)

if(WIN32)
    target_link_libraries(aeronet_sys PUBLIC ws2_32 bcrypt)
endif()

target_include_directories(aeronet_sys
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# The address spaces of Local Network Access, on every platform
AeronetAddUnitTest(
    address-space_test
    test/address-space_test.cpp
    LIBRARIES
    aeronet_sys
)

# errno-throw is portable (pure C++ exception test)
AeronetAddUnitTest(
    errno-throw_test
    test/errno-throw_test.cpp
    LIBRARIES
    aeronet_sys
)

AeronetAddUnitTest(
    adaptive-poll-timeout_test
    test/adaptive-poll-timeout_test.cpp
    LIBRARIES
    aeronet_sys
)
# sendfile of File copies (duplicated descriptors) over a real TCP connection, on every platform
AeronetAddUnitTest(
    file-sendfile_test
    test/file-sendfile_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

# The secure random generator of the operating system (getrandom() failures emulated on Linux)
AeronetAddUnitTest(
    secure-random_test
    test/secure-random_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

# Interest set semantics of EventLoop::add / mod over a real TCP connection, on every backend
AeronetAddUnitTest(
    event-loop-interest_test
    test/event-loop-interest_test.cpp
    LIBRARIES
    aeronet_sys
)

# EventFd and TimerFd watched by an EventLoop, on every platform
AeronetAddUnitTest(
    wakeup-fds_test
    test/wakeup-fds_test.cpp
    LIBRARIES
    aeronet_sys
)

# Background host name resolution (getaddrinfo delayed or failed by an override on POSIX)
AeronetAddUnitTest(
    host-resolver_test
    test/host-resolver_test.cpp
    LIBRARIES
    aeronet_sys
    aeronet_basic_test_support
)

# The regions of files loaded recently (allocation failures emulated on Linux)
AeronetAddUnitTest(
    recent-file-loads_test
    test/recent-file-loads_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

if(WIN32)
    # File::load() and FileLoader where the system cannot tell what the page cache holds
    AeronetAddUnitTest(
        file-load_test
        test/file-load_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    # The loopback TCP socket pair standing for eventfd / pipes on Windows
    AeronetAddUnitTest(
        local-socket-pair_test
        test/local-socket-pair_test.cpp
        LIBRARIES
        aeronet_sys
    )
endif()

# Threads started on demand, stopped once idle, bounded queue (thread creation failures emulated on Linux)
AeronetAddUnitTest(
    thread-pool_test
    test/thread-pool_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

# The remaining sys tests use Linux-specific APIs (epoll, eventfd, timerfd,
# accept4, zerocopy, AF_UNIX socketpair) or dlsym/RTLD_NEXT overrides.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")

    AeronetAddUnitTest(
        base-fd_test
        test/base-fd_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        connection_test
        test/connection_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        event-fd_test
        test/event-fd_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        event-loop_test
        test/event-loop_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        file-loader_test
        test/file-loader_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        file_test
        test/file_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        socket_test
        test/socket_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        socket-ops_test
        test/socket-ops_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        sigpipe-blocker_test
        test/sigpipe-blocker_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        unix-socket_test
        test/unix-socket_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        tcp-connector_test
        test/tcp-connector_test.cpp
        LIBRARIES
        aeronet_sys
    )

    AeronetAddUnitTest(
        transport_test
        test/transport_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        timer-fd_test
        test/timer-fd_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        test-transport_test
        test/test-transport_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

    AeronetAddUnitTest(
        zerocopy_test
        test/zerocopy_test.cpp
        LIBRARIES
        aeronet_basic_test_support
    )

endif()
