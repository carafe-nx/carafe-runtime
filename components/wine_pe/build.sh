#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob
export LC_ALL=C

if (( $# != 2 )); then
    printf 'Usage: %s <build-root> <staging-directory>\n' "$0" >&2
    exit 2
fi

component_directory=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
cache_directory="$(realpath -m -- "$1")/wine_pe"
staging_directory=$(realpath -m -- "$2")
source_directory="$cache_directory/source"
object_directory="$cache_directory/obj"
payload_directory="$cache_directory/payload"
stamp="$cache_directory/build.stamp"
jobs=${JOBS:-$(nproc)}
export PATH="${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}/bin:$PATH"

source "$component_directory/revision.txt"

built_in_patches=("$component_directory"/patches/*.patch)
extra_patches=()
if [[ -n ${CARAFE_EXTRA_PATCHES_DIR:-} ]]; then
    extra_patches=("$CARAFE_EXTRA_PATCHES_DIR"/wine_pe/*.patch)
fi

input_fingerprint() {
    sha256sum -- "$component_directory/build.sh" "$component_directory/revision.txt" \
        "${built_in_patches[@]}" "${extra_patches[@]}" || return
    printf '%s\n' "${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}"
}

prepare_source() {
    mkdir -p -- "$source_directory"
    git -C "$source_directory" init -q
    git -C "$source_directory" config core.autocrlf false
    if ! git -C "$source_directory" cat-file -e "$REVISION^{commit}" 2>/dev/null; then
        git -C "$source_directory" fetch --depth=1 "$URL" "$REVISION"
    fi
    git -C "$source_directory" checkout -q --detach --force "$REVISION"
    git -C "$source_directory" clean -dfqx
    local patch
    for patch in "${built_in_patches[@]}" "${extra_patches[@]}"; do
        git -C "$source_directory" apply -- "$(realpath -- "$patch")"
    done
}

dll_targets=(dlls/wow64/aarch64-windows/wow64.dll)
for module in ntdll kernelbase kernel32 dinput dinput8 xaudio2_{0..9}; do
    for architecture in aarch64-windows i386-windows; do
        dll_targets+=("dlls/$module/$architecture/$module.dll")
    done
done

build_dlls() {
    (
        cd -- "$object_directory"
        "$source_directory/configure" --enable-archs=aarch64,arm64ec,i386 \
            --disable-winebox64 --disable-winebox64ec \
            --disable-tests --without-x --without-freetype --without-alsa --without-pulse \
            --without-dbus --without-fontconfig --without-udev --without-usb \
            --without-gstreamer --enable-winegstreamer --without-vulkan \
            i386_CFLAGS="-O2 -march=i586 -msse2"
        make -j "$jobs" include/all "${dll_targets[@]}"
    )

    local target
    for target in "${dll_targets[@]}"; do
        llvm-strip --strip-debug -o "$payload_directory/${target#dlls/*/}" "$object_directory/$target"
    done
}

artifacts_ready() {
    local target
    for target in "${dll_targets[@]}"; do
        [[ -s $payload_directory/${target#dlls/*/} ]] || return 1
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
    rm -rf -- "$object_directory" "$payload_directory"
    mkdir -p -- "$object_directory" "$payload_directory"/{aarch64-windows,i386-windows}
    build_dlls
    artifacts_ready
    printf '%s\n' "$fingerprint" > "$stamp"
fi

for architecture in aarch64-windows i386-windows; do
    install -d -- "$staging_directory/$architecture"
    install -m 0644 -- "$payload_directory/$architecture"/*.dll "$staging_directory/$architecture/"
done
