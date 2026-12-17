#!/bin/sh
# Build a release extension and benchmark it. Usage: scripts/bench.sh [MB per file] [files]
set -eu
cd "$(dirname "$0")/.."
[ -f third_party/libduckdb/duckdb.h ] || scripts/download_duckdb.sh 2.0.1
run_quiet() {
    log=$(mktemp)
    if ! "$@" >"$log" 2>&1; then
        cat "$log" >&2
        rm -f "$log"
        exit 1
    fi
    rm -f "$log"
}
run_quiet cmake --preset release
run_quiet cmake --build --preset release --target x12_bench
cache=build/release/CMakeCache.txt
build_type=$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$cache")
compiler=$(sed -En 's/^set\(CMAKE_CXX_COMPILER_(ID|VERSION) "(.*)"\)$/\2/p' \
    build/release/CMakeFiles/*/CMakeCXXCompiler.cmake | tr '\n' ' ')
if [ "$build_type" != Release ]; then
    echo "refusing to benchmark a $build_type build" >&2
    exit 1
fi
case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) PATH="$PWD/third_party/libduckdb:$PATH" ;; # duckdb.dll
esac
if [ "$(uname -s)" = Darwin ]; then
    cpu=$(sysctl -n machdep.cpu.brand_string)
    cores=$(sysctl -n hw.ncpu)
else
    cpu=$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -n 1)
    cores=$(nproc)
fi
echo "$cpu, $cores cores, $(uname -sm), ${compiler}$build_type"
build/release/x12_bench build/release/x12.duckdb_extension "${1:-256}" "${2:-4}"
