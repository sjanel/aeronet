#!/usr/bin/env bash
# Fuzzes every FUZZ_TEST of the fuzz executables of a build tree configured with -D FUZZTEST_FUZZING_MODE=ON
# (docs/development/testing.md#fuzzing), as many at a time as there are CPUs, each for the same duration.
#
# The corpus of a test is read from and written back to <corpus-dir>/<executable>/<Suite.Test>, so that the next run
# resumes from it. The failing inputs are written to <crash-dir>, with the log of their test. Exits with 1 when a test
# fails.
#
# Usage: scripts/run-fuzz-tests.sh <build-dir> <duration of each test: 30s, 10m, 1h...> <corpus-dir> <crash-dir>

set -euo pipefail

if (($# != 4)); then
  echo "Usage: $0 <build-dir> <duration of each test: 30s, 10m, 1h...> <corpus-dir> <crash-dir>" >&2
  exit 2
fi

build_dir=$1 duration=$2 corpus_dir=$3 crash_dir=$4
mkdir -p "$corpus_dir" "$crash_dir"
logs_dir=$(mktemp -d)
trap 'rm -rf "$logs_dir"' EXIT

# Fuzzes the test of a '<executable><tab><Suite.Test>' line, its output in a log file. A crash, an input running for more
# than 10 s or a process above 2 GiB fails it. With the default quarantine of AddressSanitizer (256 MiB of freed blocks),
# the zlib states of the WebSocket tests alone reach this limit, and the tests run about half as fast. The stack limit is
# 256 KiB instead of 128: glaze bounds the nesting of a JSON document at 256 levels, which takes about 130 KiB with
# AddressSanitizer and the coverage instrumentation. The scripts of the web tests may use 4 MiB (fuzz::PageConfig()),
# beyond which the page throws a RangeError: only the stack that exceeds it fails them, within the 8 MiB of the thread.
# shellcheck disable=SC2317 # called by xargs
fuzz_one() {
  local exe test name corpus log stack_limit_kb=256
  IFS=$'\t' read -r exe test <<<"$1"
  name=$(basename "$exe")
  corpus="$corpus_dir/$name/$test"
  log="$logs_dir/$name.$test.log"
  mkdir -p "$corpus"
  if [[ "$name" == web-* ]]; then
    stack_limit_kb=6144
  fi
  if FUZZTEST_TESTSUITE_IN_DIR="$corpus" FUZZTEST_TESTSUITE_OUT_DIR="$corpus" FUZZTEST_REPRODUCERS_OUT_DIR="$crash_dir" \
    ASAN_OPTIONS="quarantine_size_mb=32${ASAN_OPTIONS:+:$ASAN_OPTIONS}" \
    UBSAN_OPTIONS='halt_on_error=1 abort_on_error=1 print_stacktrace=1' \
    "$exe" --corpus_database= --fuzz="$test" --fuzz_for="$duration" --time_limit_per_input=10s --rss_limit_mb=2048 \
    --stack_limit_kb="$stack_limit_kb" \
    >"$log" 2>&1; then
    echo "PASSED $name $test ($(find "$corpus" -type f | wc -l) corpus inputs)"
  else
    cp "$log" "$crash_dir/"
    echo "FAILED $name $test, log: $crash_dir/$(basename "$log")"
    tail -n 60 "$log"
    return 1
  fi
}
export -f fuzz_one
export duration corpus_dir crash_dir logs_dir

# One '<executable><tab><Suite.Test>' line per test. The list goes to stdout, the banner of the fuzzing mode to stderr.
tests_file="$logs_dir/tests"
for exe in "$build_dir"/fuzz/*_fuzz; do
  [[ -x "$exe" ]] || continue
  "$exe" --list_fuzz_tests 2>/dev/null | sed -n "s|^\[\*\] Fuzz test: |$exe\t|p"
done >"$tests_file"
if [[ ! -s "$tests_file" ]]; then
  echo "No FUZZ_TEST in $build_dir/fuzz/*_fuzz" >&2
  exit 2
fi

echo "Fuzzing $(wc -l <"$tests_file") tests for $duration each, $(nproc) at a time"
# xargs runs all the tests, then exits with 123 if one of them failed.
# shellcheck disable=SC2016 # expanded by the bash of xargs
if xargs -d '\n' -n 1 -P "$(nproc)" bash -c 'fuzz_one "$0"' <"$tests_file"; then
  exit 0
fi
exit 1
