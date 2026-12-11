#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob
export LC_ALL=C

if (( $# != 1 )); then
    printf 'Usage: %s <build-root-under-/build>\n' "$0" >&2
    exit 2
fi

component_directory=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
cache_directory=$(realpath -m -- "$1/wine_unix")
if [[ $(uname -s) != Linux || $cache_directory != /build/* ]] || ! mountpoint -q /build; then
    printf 'Wine Unix requires the Linux Docker volume mounted at /build.\n' >&2
    exit 2
fi

require_volume_file_system() {
    case $(stat -f -c %T -- "$1") in
        ext2/ext3|xfs|btrfs|zfs) ;;
        *) printf 'Wine Unix cache path is not on a local Linux file system: %s\n' "$1" >&2; exit 2 ;;
    esac
}

volume_ancestor=$cache_directory
while [[ ! -e $volume_ancestor ]]; do
    volume_ancestor=$(dirname -- "$volume_ancestor")
done
require_volume_file_system /build
require_volume_file_system "$volume_ancestor"

source "$component_directory/revision.txt"

source_directory=$cache_directory/source
git_cache=$cache_directory/autorun.git
headers_directory=$cache_directory/headers
object_directory=$cache_directory/obj
stamp=$cache_directory/build.stamp
jobs=${JOBS:-$(nproc)}
export DEVKITPRO=$(realpath -m -- "${DEVKITPRO:-/opt/devkitpro}")
export WINE_NX_LLVM_MINGW=$(realpath -m -- "${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}")
export PATH="$WINE_NX_LLVM_MINGW/bin:$PATH"
compiler=$DEVKITPRO/devkitA64/bin/aarch64-none-elf-gcc

built_in_patches=("$component_directory"/patches/*.patch)
extra_patches=()
if [[ -n ${CARAFE_EXTRA_PATCHES_DIR:-} ]]; then
    extra_patches=("$CARAFE_EXTRA_PATCHES_DIR"/wine_unix/*.patch)
fi

input_fingerprint() {
    sha256sum -- "$component_directory"/{build.sh,revision.txt,CMakeLists.txt,wine_unix_exports.cmake} \
        "${built_in_patches[@]}" "${extra_patches[@]}" || return
    printf '%s\n' "$DEVKITPRO" "$WINE_NX_LLVM_MINGW"
    "$compiler" --version || return
    "$WINE_NX_LLVM_MINGW/bin/aarch64-w64-mingw32-clang" --version || return
    local sdk_manifest=$DEVKITPRO/portlibs/switch/share/switch-dev.json
    if [[ -f $sdk_manifest ]]; then
        sha256sum -- "$sdk_manifest"
    fi
}

archive_source() {
    local checkout
    if [[ -n ${CARAFE_SOURCE_DIR:-} && -e $CARAFE_SOURCE_DIR/external/autorun/.git ]]; then
        checkout=$(realpath -- "$CARAFE_SOURCE_DIR/external/autorun")
        if git -c "safe.directory=$checkout" -C "$checkout" cat-file -e "$REVISION^{commit}" 2>/dev/null; then
            git -c "safe.directory=$checkout" -C "$checkout" archive "$REVISION"
            return
        fi
    fi

    git init --bare -q "$git_cache" >&2 || return
    if ! git --git-dir="$git_cache" cat-file -e "$REVISION^{commit}" 2>/dev/null; then
        git --git-dir="$git_cache" fetch --no-tags --depth=1 "$URL" "$REVISION" >&2 || return
    fi
    git --git-dir="$git_cache" archive "$REVISION"
}

validate_patch() {
    local patch=$1 path
    local paths
    paths=$(git apply --numstat -- "$patch") || return
    [[ -n $paths ]] || return 1
    while IFS=$'\t' read -r _ _ path; do
        case $path in
            *[Bb][Oo][Xx]64*|*[Ss][Dd][Ll]2*|*usb_storage*|*launcher*|*forwarder*|*pe_real_report*|*dxvk_releases*)
                return 1 ;;
        esac
    done <<< "$paths"
}

prepare_source() {
    archive_source | tar -xf - -C "$source_directory"
    local patch
    for patch in "${built_in_patches[@]}" "${extra_patches[@]}"; do
        patch=$(realpath -- "$patch")
        if ! validate_patch "$patch"; then
            printf 'Patch is invalid or touches an excluded component: %s\n' "$patch" >&2
            return 1
        fi
        (cd -- "$source_directory" && git apply -- "$patch")
        printf 'Wine Unix: applied %s\n' "${patch##*/}"
    done
}

abi_headers=(include/wine/server_protocol.h dlls/ntdll/ntsyscalls.h dlls/win32u/win32syscalls.h)

build_headers() {
    (
        cd -- "$source_directory"
        perl tools/make_requests
        perl tools/make_specfiles
        grep -qx "#define SERVER_PROTOCOL_VERSION $SERVER_PROTOCOL_VERSION" "${abi_headers[0]}"
    )
    (
        cd -- "$object_directory"
        "$source_directory/configure" --enable-archs=aarch64,arm64ec,i386 \
            --disable-winebox64 --disable-winebox64ec \
            --disable-tests --without-x --without-freetype --without-alsa --without-pulse \
            --without-dbus --without-fontconfig --without-udev --without-usb \
            --without-gstreamer --enable-winegstreamer --without-vulkan
        make -j "$jobs" include/all
    )
    local header
    for header in "${abi_headers[@]}"; do
        install -D -m 0644 "$source_directory/$header" "$headers_directory/${header#include/}"
    done
}

artifacts_ready() {
    local header archive
    for header in "${abi_headers[@]}"; do
        [[ -s $headers_directory/${header#include/} ]] || return 1
    done
    for archive in ntdll_unix win32u gpu_unix crypt32_unix; do
        [[ -s $cache_directory/libcarafe_wine_$archive.a ]] || return 1
    done
    [[ -s $cache_directory/wine_unix_exports.cmake &&
       -s $object_directory/include/objidlbase.h &&
       -s $source_directory/include/winternl.h ]] &&
        grep -qx "#define SERVER_PROTOCOL_VERSION $SERVER_PROTOCOL_VERSION" "$headers_directory/wine/server_protocol.h"
}

mkdir -p -- "$cache_directory"
exec 9>"$cache_directory/.lock"
flock 9

fingerprint=$(input_fingerprint | sha256sum)
fingerprint=${fingerprint%% *}
if [[ -f $stamp && $(<"$stamp") == "$fingerprint" ]] && artifacts_ready; then
    printf 'Wine Unix cache hit: %s\n' "$cache_directory"
    exit
fi

rm -f -- "$stamp"
rm -rf -- "$source_directory" "$headers_directory" "$object_directory"
mkdir -p -- "$source_directory" "$headers_directory" "$object_directory"
prepare_source
build_headers
cmake -S "$component_directory" -B "$object_directory/switch" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$source_directory/horizon-wine/cmake/switch-devkitA64.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DWINE_SOURCE_DIR="$source_directory" \
    -DWINE_GENERATED_INCLUDE_DIR="$object_directory/include" -DCMAKE_ARCHIVE_OUTPUT_DIRECTORY="$cache_directory"
cmake --build "$object_directory/switch" --parallel "$jobs"
install -m 0644 "$component_directory/wine_unix_exports.cmake" "$cache_directory/wine_unix_exports.cmake"
artifacts_ready
printf '%s\n' "$fingerprint" > "$stamp"
printf 'Wine Unix exports: %s/wine_unix_exports.cmake\n' "$cache_directory"
