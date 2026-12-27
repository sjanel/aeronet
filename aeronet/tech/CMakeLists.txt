# CMake for aeronet library nested structure

aux_source_directory(src TECH_SOURCES)

if(NOT AERONET_ENABLE_GLAZE)
    list(REMOVE_ITEM TECH_SOURCES src/config-file.cpp)
endif()

AeronetAddProjectLibrary(aeronet_tech ${TECH_SOURCES})
target_include_directories(aeronet_tech
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# amc (header-only) is included by the public headers. amc::amc comes from its package, or is the alias defined by a
# downloaded amc.
target_link_libraries(aeronet_tech PUBLIC amc::amc)

if(AERONET_ENABLE_GLAZE)
    target_link_libraries(aeronet_tech PUBLIC glaze::glaze)
    target_compile_definitions(aeronet_tech PUBLIC AERONET_ENABLE_GLAZE)
endif()

# The protobuf support is header-only: the aeronet libraries do not use protobuf, the targets whose public headers
# include protobuf link it as INTERFACE (aeronet_version).
if(AERONET_ENABLE_PROTOBUF)
    target_compile_definitions(aeronet_tech PUBLIC AERONET_ENABLE_PROTOBUF)
    if(AERONET_PROTOBUF_RUNTIME STREQUAL "lite")
        target_compile_definitions(aeronet_tech PUBLIC AERONET_PROTOBUF_LITE)
    endif()
endif()

AeronetAddUnitTest(
    amc-type-traits_test
    test/amc-type-traits_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    ascii-whitespace-tokens-iterator_test
    test/ascii-whitespace-tokens-iterator_test.cpp
)

AeronetAddUnitTest(
    base64_test
    test/base64_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    bytes-string_test
    test/bytes-string_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    cctype_test
    test/cctype_test.cpp
)

AeronetAddUnitTest(
    char-hexadecimal-converter_test
    test/char-hexadecimal-converter_test.cpp
)

AeronetAddUnitTest(
    city-hash_test
    test/city-hash_test.cpp
)

AeronetAddUnitTest(
    decimal-writer_test
    test/decimal-writer_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    duration-string_test
    test/duration-string_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    dynamic-concatenated-strings_test
    test/dynamic-concatenated-strings_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    endian_test
    test/endian_test.cpp
)

AeronetAddUnitTest(
    find-char_test
    test/find-char_test.cpp
)

AeronetAddUnitTest(
    format-lite_test
    test/format-lite_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    hash-map_test
    test/hash-map_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

if(AERONET_ENABLE_GLAZE)
    AeronetAddUnitTest(
        glaze-adapters_test
        test/glaze-adapters_test.cpp
        LIBRARIES
        aeronet_tech
    )
endif()

AeronetAddUnitTest(
    http-constants_test
    test/http-constants_test.cpp
)

if(AERONET_ENABLE_GLAZE)
    AeronetAddUnitTest(
        json-serializer_test
        test/json-serializer_test.cpp
        LIBRARIES
        aeronet_tech
    )
endif()

AeronetAddUnitTest(
    log-escape_test
    src/log-escape.cpp
    test/log-escape_test.cpp
)

AeronetAddUnitTest(
    log_test
    test/log_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    lower-ascii-key_test
    test/lower-ascii-key_test.cpp
)

AeronetAddUnitTest(
    mime-mappings_test
    src/mime-mappings.cpp
    test/mime-mappings_test.cpp
)

AeronetAddUnitTest(
    memory-utils_test
    test/memory-utils_test.cpp
)

AeronetAddUnitTest(
    nchars_test
    test/nchars_test.cpp
)

AeronetAddUnitTest(
    ndigits_test
    test/ndigits_test.cpp
)

AeronetAddUnitTest(
    object-array-pool_test
    test/object-array-pool_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    object-pool_test
    test/object-pool_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    raw-bytes_test
    test/raw-bytes_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    safe-cast_test
    test/safe-cast_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    saturate-cast_test
    test/saturate-cast_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    search-crlf_test
    test/search-crlf_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    simple-charconv_test
    test/simple-charconv_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    static-concatenated-strings_test
    test/static-concatenated-strings_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    static-string-view-helpers_test
    test/static-string-view-helpers_test.cpp
)

AeronetAddUnitTest(
    string-equal-ignore-case_test
    test/string-equal-ignore-case_test.cpp
)

AeronetAddUnitTest(
    sv-buffer_test
    test/sv-buffer_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

AeronetAddUnitTest(
    timedef_test
    test/timedef_test.cpp
)

AeronetAddUnitTest(
    timestring_test
    test/timestring_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    swar_test
    test/swar_test.cpp
)

AeronetAddUnitTest(
    tolower-str_test
    test/tolower-str_test.cpp
)

AeronetAddUnitTest(
    toupperlower_test
    test/toupperlower_test.cpp
)

AeronetAddUnitTest(
    url-char-class_test
    test/url-char-class_test.cpp
)

AeronetAddUnitTest(
    url-encode-decode_test
    test/url-encode-decode_test.cpp
    LIBRARIES
    aeronet_tech
)

AeronetAddUnitTest(
    utf8-scalar_test
    test/utf8-scalar_test.cpp
)

AeronetAddUnitTest(
    malloc-fail-after_test
    test/malloc-fail-after_test.cpp
    LIBRARIES
    aeronet_basic_test_support
)

