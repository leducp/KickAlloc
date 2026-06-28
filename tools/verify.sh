#!/usr/bin/env bash
# Full verification sweep: Release (stats on + off + malloc override), Debug
# (death tests + MPSC asserts live), and the TSan concurrency suite.
# Requires the Conan venv (.venv) -- see tools/setup.
set -euo pipefail

cd "$(dirname "$0")/.."
source .venv/bin/activate

run() { echo "==> $*"; "$@"; }

# --- Release: stats on/off suites + global + malloc override ---
run conan install conan/conanfile.py -o unit_tests=True --output-folder=build --build=missing
run cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=build/conan_toolchain.cmake \
    -DBUILD_UNIT_TESTS=ON -DKICKALLOC_OVERRIDE_MALLOC=ON -DCMAKE_BUILD_TYPE=Release
run cmake --build build -j
(cd build && run ctest --output-on-failure)

# --- Debug: asserts + death tests live ---
run conan install conan/conanfile.py -o unit_tests=True -s build_type=Debug \
    --output-folder=build-debug --build=missing
run cmake -S . -B build-debug -DCMAKE_TOOLCHAIN_FILE=build-debug/conan_toolchain.cmake \
    -DBUILD_UNIT_TESTS=ON -DKICKALLOC_OVERRIDE_MALLOC=ON -DCMAKE_BUILD_TYPE=Debug
run cmake --build build-debug -j
(cd build-debug && run ctest --output-on-failure)

# --- TSan: concurrency suite straight against the Conan gtest cache ---
# (The CMake TSan config needs its own Conan profile; this direct build is the
# reliable path. Always run after touching the lock-free code.)
# Not every cached package is ABI-compatible (Debug builds, old profiles):
# try candidates until one links. Compile diagnostics go to a log so a genuine
# compile error is distinguishable from "no compatible gtest".
# (Coverage note: the TSan pass runs the stats-ON layout only; the nostats
# layout differs only by two diagnostic atomics and is exercised un-sanitized
# by kickalloc_unit_nostats.)
TSAN_BIN=$(mktemp -u /tmp/kickalloc_tsan.XXXXXX)
TSAN_LOG=$(mktemp /tmp/kickalloc_tsan_build.XXXXXX.log)
TSAN_OK=0
for GTEST_PKG in "$HOME"/.conan2/p/b/gtest*/p; do
    if g++ -std=c++17 -g -O1 -fsanitize=thread -Ilib/include -I"$GTEST_PKG/include" \
        tests/unit/fixed_pool-t.cc tests/unit/concurrency-t.cc \
        lib/src/os.cc lib/src/pool_allocator.cc \
        -L"$GTEST_PKG/lib" -lgmock_main -lgmock -lgtest -lpthread \
        -o "$TSAN_BIN" 2>"$TSAN_LOG"; then
        echo "==> TSan suite against $GTEST_PKG"
        run "$TSAN_BIN"
        rm -f "$TSAN_BIN"
        TSAN_OK=1
        break
    fi
done
if [ "$TSAN_OK" -ne 1 ]; then
    echo "ERROR: TSan suite failed to build against every Conan gtest package;" >&2
    echo "       last compiler output:" >&2
    cat "$TSAN_LOG" >&2
    rm -f "$TSAN_LOG"
    exit 1
fi
rm -f "$TSAN_LOG"

echo "ALL VERIFICATION PASSES COMPLETE"
