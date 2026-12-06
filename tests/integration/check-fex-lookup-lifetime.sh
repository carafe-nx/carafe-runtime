#!/usr/bin/env bash
set -euo pipefail

if (( $# != 2 )); then
    printf 'Usage: %s <prepared-fex-source> <host-build-directory>\n' "$0" >&2
    exit 2
fi

test "$(uname -m)" = aarch64
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
source_dir=$(realpath "$1")
build=$(realpath -m "$2")
compiler=${CXX:-/opt/llvm-mingw/bin/clang++}
c_compiler=${CC:-/opt/llvm-mingw/bin/clang}
horizon=$root/components/fex/horizon

cmake -S "$source_dir" -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$c_compiler" -DCMAKE_CXX_COMPILER="$compiler" \
    -DBUILD_TESTING=OFF -DBUILD_FEXCONFIG=OFF -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF \
    -DENABLE_LTO=OFF -DENABLE_OFFLINE_TELEMETRY=OFF -DBUILD_STEAM_SUPPORT=ON \
    -DCMAKE_CXX_SCAN_FOR_MODULES=OFF -DTUNE_CPU=none \
    -DCMAKE_CXX_FLAGS="-DFEX_HORIZON_CACHE_TEST -I$horizon"
cmake --build "$build" --target FEXCore FEXCore_Base JemallocDummy fmt xxhash cephes_128bit softfloat_3e \
    --parallel "${JOBS:-2}"

"$compiler" -std=c++20 -O2 -Wall -Wextra -Werror \
    -DARCHITECTURE_arm64=1 -DFEX_DISABLE_TELEMETRY=1 -DFEX_HORIZON_CACHE_TEST \
    -I"$horizon" -isystem "$source_dir/FEXCore/include" -isystem "$source_dir/FEXHeaderUtils" \
    -isystem "$source_dir/External/fmt/include" -isystem "$source_dir/External/xxhash" \
    -isystem "$source_dir/External/unordered_dense/include" \
    -isystem "$build/generated" -isystem "$build/include" -isystem "$build/FEXCore/Source" \
    "$root/tests/integration/fex_lookup_lifetime.cpp" -Wl,--start-group \
    "$build/FEXCore/Source/libFEXCore.a" "$build/FEXCore/Source/libFEXCore_Base.a" \
    "$build/FEXCore/Source/libJemallocDummy.a" "$build/External/fmt/libfmt.a" \
    "$build/External/xxhash/cmake_unofficial/libxxhash.a" "$build/External/cephes/libcephes_128bit.a" \
    "$build/External/SoftFloat-3e/libsoftfloat_3e.a" -Wl,--end-group -pthread -o "$build/fex-lookup-lifetime"
"$build/fex-lookup-lifetime"
