#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob
export LC_ALL=C

if (( $# != 2 )); then
    printf 'Usage: %s <build-root> <staging-directory>\n' "$0" >&2
    exit 2
fi

component_directory=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
cache_directory="$(realpath -m -- "$1")/fex"
staging_directory=$(realpath -m -- "$2")
source_directory="$cache_directory/source"
wow64_build="$cache_directory/wow64"
arm64ec_build="$cache_directory/arm64ec"
stamp="$cache_directory/build.stamp"
jobs=${JOBS:-$(nproc)}
export PATH="${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}/bin:$PATH"

source "$component_directory/revision.txt"

built_in_patches=("$component_directory"/patches/*.patch)
extra_patches=()
if [[ -n ${CARAFE_EXTRA_PATCHES_DIR:-} ]]; then
    extra_patches=("$CARAFE_EXTRA_PATCHES_DIR"/fex/*.patch)
fi

input_fingerprint() {
    sha256sum -- "$component_directory/build.sh" "$component_directory/revision.txt" \
        "$component_directory"/horizon/* "${built_in_patches[@]}" "${extra_patches[@]}" || return
    printf '%s\n' "${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}"
}

prepare_source() {
    mkdir -p -- "$source_directory"
    git -C "$source_directory" init -q
    git -C "$source_directory" config core.autocrlf false
    git -C "$source_directory" config remote.origin.url "$URL"
    if ! git -C "$source_directory" cat-file -e "$REVISION^{commit}" 2>/dev/null; then
        git -C "$source_directory" fetch --depth=1 origin "$REVISION"
    fi
    git -C "$source_directory" checkout -q --detach --force "$REVISION"
    git -C "$source_directory" clean -dfqx
    git -C "$source_directory" submodule update --init --checkout --depth=1 \
        External/fmt External/xxhash External/range-v3 External/unordered_dense \
        External/rpmalloc Source/Common/cpp-optparse
    git -C "$source_directory" apply -- "$component_directory/horizon/horizon.patch"
    local patch
    for patch in "${built_in_patches[@]}" "${extra_patches[@]}"; do
        git -C "$source_directory" apply -- "$(realpath -- "$patch")"
    done
}

build_module() {
    local build_directory=$1 mingw_triple=$2 target=$3
    cmake -S "$source_directory" -B "$build_directory" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$source_directory/Data/CMake/toolchain_mingw.cmake" \
        -DMINGW_TRIPLE="$mingw_triple" -DCMAKE_BUILD_TYPE=Release \
        -DOVERRIDE_VERSION="$VERSION" -DOVERRIDE_HASH="$REVISION" \
        -DENABLE_LTO=OFF -DBUILD_TESTING=OFF -DBUILD_FEXCONFIG=OFF \
        -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF -DENABLE_OFFLINE_TELEMETRY=OFF -DTUNE_CPU=none \
        -DFEX_HORIZON=ON -DFEX_HORIZON_ABI_DIR="$component_directory/horizon"
    cmake --build "$build_directory" --target "$target" -j "$jobs"
}

artifacts=("$wow64_build/Bin/libwow64fex.dll" "$arm64ec_build/Bin/libarm64ecfex.dll")
artifacts_ready() {
    local artifact
    for artifact in "${artifacts[@]}"; do
        [[ -s $artifact ]] || return 1
    done
}

mkdir -p -- "$cache_directory"
exec 9>"$cache_directory/.lock"
flock 9

fingerprint=$(input_fingerprint | sha256sum)
fingerprint=${fingerprint%% *}
if ! [[ -f $stamp && $(<"$stamp") == "$fingerprint" ]] || ! artifacts_ready; then
    rm -f -- "$stamp"
    prepare_source
    rm -rf -- "$wow64_build" "$arm64ec_build"
    build_module "$wow64_build" aarch64-w64-mingw32 wow64fex
    build_module "$arm64ec_build" arm64ec-w64-mingw32 arm64ecfex
    artifacts_ready
    printf '%s\n' "$fingerprint" > "$stamp"
fi

install -d -- "$staging_directory"
install -m 0644 -- "${artifacts[@]}" "$staging_directory/"
