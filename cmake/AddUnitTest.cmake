# ---------------------------------------------------------------------------
# Windows runtime DLL path injection for CTest
# ---------------------------------------------------------------------------
# When Ninja + MSVC is used outside a VS Developer Command Prompt the vcpkg
# applocal.ps1 post-build step fails silently (dumpbin not found), so test
# executables cannot locate their shared-library dependencies at runtime
# (exit code 0xc0000135 = STATUS_DLL_NOT_FOUND).  This helper function
# prepends the required DLL directories to the PATH of every CTest test.
function(_aeronet_inject_dll_path test_name)
  if(NOT WIN32)
    return()
  endif()
  set(_dirs "")
  # vcpkg shared libraries: protobuf, CURL, abseil, brotli, spdlog, etc.
  if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR NOT CMAKE_BUILD_TYPE)
      list(APPEND _dirs "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/bin")
    else()
      list(APPEND _dirs "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin")
    endif()
  endif()
  # System OpenSSL: OPENSSL_INCLUDE_DIR = <root>/include → DLLs live in <root>/bin
  if(DEFINED OPENSSL_INCLUDE_DIR AND OPENSSL_INCLUDE_DIR)
    get_filename_component(_ssl_root "${OPENSSL_INCLUDE_DIR}" DIRECTORY)
    if(EXISTS "${_ssl_root}/bin")
      list(APPEND _dirs "${_ssl_root}/bin")
    endif()
  endif()
  list(REMOVE_DUPLICATES _dirs)
  foreach(_dir IN LISTS _dirs)
    if(EXISTS "${_dir}")
      set_property(TEST "${test_name}" APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:${_dir}")
    endif()
  endforeach()
endfunction()

# Register the GoogleTest shards of a slow test executable as separate tests, ${name}_shard0 to ${name}_shard<N-1>, that
# ctest runs in parallel. Its tests must pass in any order (aeronet/reset-before-each-test.hpp).
function(_aeronet_add_sharded_test name nb_shards)
  math(EXPR _last_shard "${nb_shards} - 1")
  foreach(_shard RANGE ${_last_shard})
    add_test(NAME ${name}_shard${_shard} COMMAND ${name})
    set_tests_properties(${name}_shard${_shard} PROPERTIES
      ENVIRONMENT "GTEST_TOTAL_SHARDS=${nb_shards};GTEST_SHARD_INDEX=${_shard}")
    _aeronet_inject_dll_path(${name}_shard${_shard})
  endforeach()
endfunction()
# ---------------------------------------------------------------------------

# ---------------------------------------------------------------------------
# Precompiled <gtest/gtest.h> (AERONET_PRECOMPILED_HEADERS)
# ---------------------------------------------------------------------------
# Parsing <gtest/gtest.h> costs ~0.6 s per test source, about a third of its compilation. aeronet_test_pch compiles it
# once and every test executable reuses its precompiled header (REUSE_FROM), forced in front of each test source.
# Reusing a precompiled header requires the same compile flags (-fPIE of executables included) and, for Clang, the
# same macros or more: aeronet_test_pch is an executable with the properties and the gtest link of the test
# executables and no aeronet library, whose compile definitions all of them add on top. The test_support libraries
# keep their own compilation: -fPIC in shared builds.
# Not with clang-tidy, which would read the precompiled header of the compiler (refused from another Clang version), nor
# with the MSVC frontend, whose REUSE_FROM ties all the targets to the program database (.pdb) of the header.
if(AERONET_PRECOMPILED_HEADERS AND AERONET_BUILD_TESTS AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU"
   AND NOT AERONET_ENABLE_CLANG_TIDY)
  file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/aeronet_test_pch.cpp"
       CONTENT "// Holder of the precompiled header shared by the test executables (cmake/AddUnitTest.cmake).\n")
  AeronetAddProjectExecutable(aeronet_test_pch "${CMAKE_BINARY_DIR}/aeronet_test_pch.cpp")
  target_link_libraries(aeronet_test_pch PRIVATE GTest::gmock_main)
  target_precompile_headers(aeronet_test_pch PRIVATE <gtest/gtest.h>)
  if(AERONET_ENABLE_CCACHE AND CCACHE_PROGRAM)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      # ccache only caches the compilations using a Clang precompiled header without the timestamp of its build.
      target_compile_options(aeronet_test_pch PRIVATE "SHELL:-Xclang -fno-pch-timestamp")
    endif()
    # ccache caches a compilation using a precompiled header only with this sloppiness, as it sees neither the macros
    # nor the time macros that the header depends on (no test uses __DATE__ / __TIME__ / __TIMESTAMP__). On the test
    # targets only: the libraries keep all the checks of ccache. The launcher is inserted as is in the build commands:
    # its paths are quoted, as they may hold spaces ("C:/Program Files/CMake/bin/cmake.exe").
    set_property(TARGET aeronet_test_pch PROPERTY RULE_LAUNCH_COMPILE
      "\"${CMAKE_COMMAND}\" -E env CCACHE_SLOPPINESS=pch_defines,time_macros \"${CCACHE_PROGRAM}\"")
  endif()
endif()

function(_aeronet_reuse_test_pch name)
  if(TARGET aeronet_test_pch)
    target_precompile_headers(${name} REUSE_FROM aeronet_test_pch)
    get_property(_launcher TARGET aeronet_test_pch PROPERTY RULE_LAUNCH_COMPILE)
    if(_launcher)
      set_property(TARGET ${name} PROPERTY RULE_LAUNCH_COMPILE "${_launcher}")
    endif()
  endif()
endfunction()

#[[ Create an executable
Syntax:
AeronetAddExecutable(<name> src1 [src2 ...] [LIBRARIES lib1 lib2 ...] [DEFINITIONS def1 def2])
will compile an executable named <name> from source files src1 src2...
with pre-processor definitions def1 def2 (-Ddef1 -Ddef2 ... will be added to compile command)
and link against lib1 lib2 ...and libm

Examples:
AeronetAddExecutable(myexe src1.cpp)
AeronetAddExecutable(myexe src1.cpp
   LIBRARIES ${CMAKE_SOURCE_DIR}/myLib
   DEFINITIONS UNIT_TEST)
#]]
function(AeronetAddExecutable name)
  set(cur_var "sources")
  set(exe_sources "")
  set(exe_libraries "")
  set(exe_directories "")
  set(exe_include_dirs "")

  foreach(arg IN LISTS ARGN)
    if(arg STREQUAL "LIBRARIES")
      set(cur_var "libraries")
    elseif(arg STREQUAL "DIRECTORIES")
      set(cur_var "directories")
    else()
      list(APPEND exe_${cur_var} ${arg})

      if(cur_var STREQUAL "sources")
        get_filename_component(src_dir ${arg} DIRECTORY)
        list(APPEND exe_include_dirs ${src_dir})
      endif()
    endif()
  endforeach()

  AeronetAddProjectExecutable(${name} ${exe_sources})
  set_target_properties(${name} PROPERTIES
    BUILD_RPATH "${runtime_path}")
  if(exe_libraries)
    list(REMOVE_DUPLICATES exe_libraries)
  endif()
  target_link_libraries(${name} PRIVATE ${exe_libraries})
  if(exe_include_dirs)
    list(REMOVE_DUPLICATES exe_include_dirs)
  endif()
  target_include_directories(${name} PRIVATE ${exe_include_dirs} ${exe_directories})
endfunction()

#[[ Create a unit test
Syntax:
AeronetAddUnitTest(<name> src1 [src2 ...] [LIBRARIES lib1 lib2 ...] [DEFINITIONS def1 def2])
will compile an unit test named <name> from source files src1 src2...
with pre-processor definitions def1 def2 (-Ddef1 -Ddef2 ... will be added to compile command)
and link against lib1 lib2 ... and libm

Examples:
AeronetAddUnitTest(myexe src1.cpp)
AeronetAddUnitTest(myexe src1.cpp DEFINITIONS UNIT_TEST)
#]]
function(AeronetAddUnitTest name)
  set(oneValueArgs)
  set(multiValueArgs)
  cmake_parse_arguments(PARSE_ARGV 1 MY "${options}" "${oneValueArgs}" "${multiValueArgs}")

  if(AERONET_BUILD_TESTS)
    AeronetAddExecutable(${name} ${MY_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE GTest::gmock_main)
    _aeronet_reuse_test_pch(${name})

    target_include_directories(${name} PRIVATE include)

    if(MSVC)
      # Tests serializing whole configurations instantiate so many Glaze templates that their object file exceeds the
      # default MSVC limit of sections (error C1128), as for Glaze's own tests.
      target_compile_options(${name} PRIVATE /bigobj)
    endif()

    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      # gtest registers all the tests of a file from one static initialization function, too large for some GCC
      # optimization passes in big test files (ext-dce of GCC 15 skips the one of http-response_test.cpp).
      # -Wdisabled-optimization (non-Debug builds) is meant for the library code: placed after it, this keeps it quiet
      # for test files, whose test registration speed does not matter.
      target_compile_options(${name} PRIVATE -Wno-disabled-optimization)
    endif()

    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1 abort_on_error=1 print_stacktrace=1;\
                          LSAN_OPTIONS=detect_leaks=1 malloc_context_size=2 print_suppressions=0"
      WORKING_DIRECTORY ${CMAKE_HOME_DIRECTORY})
    _aeronet_inject_dll_path(${name})
  endif()
endfunction()