#!/usr/bin/env bash

# Usage: scripts/coverage.sh [REPOSITORY_DIR]
# Builds the aeronet checkout REPOSITORY_DIR (default: the checkout containing this script) with
# coverage instrumentation, runs its tests and generates the HTML report in its build-coverage/coverage-report/.
#
# By default (build mode "ram") the build tree, the profiles and the report are written in RAM, not on the SSD (see
# AGENTS.md): /dev/shm is noexec, so
# the script re-executes itself in a private user + mount namespace (still as the current user, without capabilities)
# where a fresh tmpfs, executable, is mounted. It disappears when the script ends. To keep builds incremental anyway,
# ccache uses a dedicated cache in /dev/shm (RAM, it only stores data so noexec does not matter) that survives until the
# next reboot: the SSD cache (~/.cache/ccache) is never touched. Only the final HTML report (~20 MB) is copied to the
# checkout. If the shell is not allowed to create such a namespace (AppArmor), the script logs a warning and falls back
# to build mode "ssd": the former incremental build in build-coverage/ of the checkout, with the default ccache.
# The build mode is logged at the beginning.
# Environment: VERSION (LLVM version, default 23), COVERAGE_TMPFS_SIZE (size limit of the tmpfs, default 12g),
# COVERAGE_CCACHE_SIZE (size limit of the ccache in RAM, default 512M).

set -euo pipefail

VERSION="${VERSION:-23}"
COVERAGE_TMPFS_SIZE="${COVERAGE_TMPFS_SIZE:-12g}"
COVERAGE_CCACHE_SIZE="${COVERAGE_CCACHE_SIZE:-512M}"

if [[ $# -gt 1 ]]; then
    echo "Usage: $(basename "$0") [REPOSITORY_DIR]" >&2
    exit 2
fi
REPOSITORY_DIR="${1:-$(dirname "$(realpath "$0")")/..}"

# Change to project root directory
cd "$REPOSITORY_DIR" || { echo "Failed to cd to aeronet project '$REPOSITORY_DIR'"; exit 1; }
if [[ ! -f CMakeLists.txt || ! -d aeronet ]]; then
    echo "'$REPOSITORY_DIR' does not look like an aeronet checkout" >&2
    exit 1
fi
REPOSITORY_DIR="$(pwd)"
REPORT_DIR="$REPOSITORY_DIR/build-coverage/coverage-report"

TMPFS_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/aeronet-coverage"

# AERONET_COVERAGE_MODE: "ram" (build tree in a private tmpfs, see above) or "ssd" (build-coverage/ of the checkout, the fallback).
if [[ -z "${AERONET_COVERAGE_MODE:-}" ]]; then
    # Phase 1: pick the build mode and, for "ram", re-execute this script in a namespace with an executable tmpfs
    # mounted on $TMPFS_DIR.
    # --keep-caps gives the (unprivileged) user CAP_SYS_ADMIN in the new user namespace for the mount only: setpriv
    # then drops it, so the build and the tests run with the same uid and permissions as usual.
    # It is refused when the shell has no 'userns' AppArmor permission (Ubuntu's kernel.apparmor_restrict_unprivileged_userns
    # strips the capabilities of 'unconfined' processes, e.g. a terminal outside VS Code): fall back to the SSD then.
    UNSHARE_ARGS=(--user --map-user="$(id -u)" --map-group="$(id -g)" --keep-caps --mount)
    if unshare "${UNSHARE_ARGS[@]}" true 2>/dev/null; then
        mkdir -p "$TMPFS_DIR"
        export AERONET_COVERAGE_MODE=ram TMPFS_DIR COVERAGE_TMPFS_SIZE
        exec unshare "${UNSHARE_ARGS[@]}" \
            sh -c 'mount -t tmpfs -o "size=$COVERAGE_TMPFS_SIZE,mode=755" tmpfs "$TMPFS_DIR" &&
                   exec setpriv --ambient-caps=-all --inh-caps=-all "$@"' sh "$(realpath "$0")" "$REPOSITORY_DIR"
    fi
    echo "WARNING: cannot create a user namespace with capabilities from this shell (AppArmor profile: $(cat /proc/self/attr/current 2>/dev/null || echo unknown))." >&2
    echo "         Falling back to the build on the SSD. Run from a shell with the 'userns' permission (e.g. the VS Code terminal) to build in RAM." >&2
    export AERONET_COVERAGE_MODE=ssd
fi

# Phase 2 ("ram": inside the namespace, $TMPFS_DIR is a private, executable, RAM-backed tmpfs).
DEPS_ARGS=()
if [[ "$AERONET_COVERAGE_MODE" == ram ]]; then
    BUILD_DIR="$TMPFS_DIR/build-coverage"
    echo "Coverage of $REPOSITORY_DIR - build mode: ram (build tree in $BUILD_DIR, ccache in /dev/shm)"

    # ccache in RAM, in place of the default one on the SSD (the build path is part of its keys: it is the same at each run)
    export CCACHE_DIR="/dev/shm/aeronet-coverage-ccache-$(id -u)"
    export CCACHE_MAXSIZE="$COVERAGE_CCACHE_SIZE"

    # Reuse the dependency sources already downloaded in build/_deps instead of downloading them again
    for dep in "$REPOSITORY_DIR"/build/_deps/*-src; do
        [[ -d "$dep" ]] || continue
        name="$(basename "$dep" -src)"
        DEPS_ARGS+=( "-DFETCHCONTENT_SOURCE_DIR_${name^^}=$dep" )
    done
else
    BUILD_DIR="$REPOSITORY_DIR/build-coverage"
    echo "Coverage of $REPOSITORY_DIR - build mode: ssd (build tree in $BUILD_DIR, default ccache)"
fi

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

# Incremental in "ssd" mode: only the outputs of the previous coverage run are removed (profiles, merged data, report).
# The build tree is kept, so only what changed since the last run is rebuilt.
rm -fr coverage*

# Configure with the "coverage" preset of CMakePresets.json (flags, options), in BUILD_DIR instead of its binaryDir
cmake --preset coverage -S "$REPOSITORY_DIR" -B . \
    -DCMAKE_C_COMPILER=clang-"$VERSION" \
    -DCMAKE_CXX_COMPILER=clang++-"$VERSION" \
    "${DEPS_ARGS[@]}"

cmake --build .

# Use ABSOLUTE path for profile files - ctest changes working directory per test.
# %m (binary signature) is needed on top of %p: with shared libraries each .so embeds its own profile runtime
# and writes its own profile at exit, which would otherwise overwrite the file of the executable (same pid).
export LLVM_PROFILE_FILE="$(pwd)/coverage-%p-%m.profraw"

ctest --timeout 100 --output-on-failure

llvm-profdata-"$VERSION" merge -sparse coverage-*.profraw -o coverage.profdata
echo "Created coverage.profdata"

# Find all test binaries to use as coverage objects.
# llvm-cov only reports source files that belong to the binaries passed on the command line,
# so we must include every executed *_test binary from both tests/ and aeronet/, plus the aeronet shared
# libraries (the library code lives in the .so files, not in the test binaries).
# Test binaries are taken from ctest rather than from the build tree, which is kept between runs and may
# still contain the binary of a removed test.
mapfile -t COVERAGE_BINARIES < <(ctest --show-only=json-v1 | python3 -c '
import json, sys
print("\n".join(sorted({t["command"][0] for t in json.load(sys.stdin)["tests"] if "command" in t})))')
if [[ ${#COVERAGE_BINARIES[@]} -eq 0 ]]; then
    echo "No coverage test binaries found" >&2
    exit 1
fi
mapfile -t COVERAGE_LIBRARIES < <(find aeronet -name 'libaeronet_*.so' -type f | sort)
if [[ ${#COVERAGE_LIBRARIES[@]} -eq 0 ]]; then
    echo "No aeronet shared libraries found" >&2
    exit 1
fi
MAIN_BINARY=${COVERAGE_BINARIES[0]}
OBJECT_ARGS=()
for ((i = 1; i < ${#COVERAGE_BINARIES[@]}; ++i)); do
    OBJECT_ARGS+=( -object "${COVERAGE_BINARIES[i]}" )
done
for lib in "${COVERAGE_LIBRARIES[@]}"; do
    OBJECT_ARGS+=( -object "$lib" )
done

# Ignore patterns: test files, test_support, CompilerId, _deps, and generated protobuf
IGNORE='(tests/|/test/|_test\.cpp$|test_support|CompilerId|_deps|generated/|static-string-view-helpers.hpp|internal/city_impl.hpp|internal/city.hpp)'

# Generate lcov report for Codecov
# llvm-cov-"$VERSION" export --format=lcov \
#     --instr-profile=coverage.profdata \
#     --ignore-filename-regex="$IGNORE" \
#     "$MAIN_BINARY" "${OBJECT_ARGS[@]}" > coverage.lcov

# Generate HTML report (include branch counts & line counts)
DEBUGINFOD_URLS="" llvm-cov-"$VERSION" show --format=html \
    --instr-profile=coverage.profdata \
    --ignore-filename-regex="$IGNORE" \
    --show-branches=count \
    --show-line-counts \
    --output-dir=coverage-report \
    --Xdemangler=llvm-cxxfilt-"$VERSION" \
    "$MAIN_BINARY" "${OBJECT_ARGS[@]}"

if [[ "$AERONET_COVERAGE_MODE" == ram ]]; then
    # The tmpfs disappears with this script: keep the report (only written file on the SSD)
    # build-coverage/ of the checkout only exists after a run in "ssd" mode
    rm -rf "$REPORT_DIR"
    mkdir -p "$(dirname "$REPORT_DIR")"
    cp -r coverage-report "$REPORT_DIR"
fi
echo ""
echo "Coverage report generated at: $REPORT_DIR/index.html"
echo ""

# Show quick summary
DEBUGINFOD_URLS="" llvm-cov-"$VERSION" report \
    --instr-profile=coverage.profdata \
    --ignore-filename-regex="$IGNORE" \
    --Xdemangler=llvm-cxxfilt-"$VERSION" \
    "$MAIN_BINARY" "${OBJECT_ARGS[@]}" 2>&1 | tail -1
