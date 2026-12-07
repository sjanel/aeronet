# Fuzz tests (FuzzTest, AERONET_BUILD_FUZZ_TESTS): see docs/development/testing.md#fuzzing.

# Builds all the fuzz tests, and only them: 'cmake --build <dir> --target aeronet-fuzz-tests'.
add_custom_target(aeronet-fuzz-tests)

# aeronet_add_fuzz_test(<name> src1 [src2 ...] [LIBRARIES lib1 lib2 ...])
# Under ctest, the executable runs its FUZZ_TESTs in unit-test mode: their seeds, then random inputs for about a second
# each. Without a corpus database (~/.cache/fuzztest by default), ctest does not depend on earlier fuzzing sessions.
function(aeronet_add_fuzz_test name)
  AeronetAddExecutable(${name} ${ARGN})
  link_fuzztest(${name})
  add_dependencies(aeronet-fuzz-tests ${name})
  add_test(NAME ${name} COMMAND ${name} --corpus_database=)
  set_tests_properties(${name} PROPERTIES
    LABELS fuzz
    ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1 abort_on_error=1 print_stacktrace=1")
endfunction()

if(AERONET_ENABLE_HTTP2)
  aeronet_add_fuzz_test(http2-frame_fuzz http2/http2-frame_fuzz.cpp LIBRARIES aeronet_http2)
endif()
