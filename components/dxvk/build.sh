#!/bin/sh
set -eu

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [build-dir]" >&2
    exit 2
fi

component=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$component/revision.txt"

build_dir=${1:-"$component/../../build/dxvk"}
toolchain=${WINE_NX_LLVM_MINGW:-/opt/llvm-mingw}/bin
dlls='d3d8.dll d3d9.dll d3d10core.dll d3d11.dll dxgi.dll'
export LC_ALL=C
set --
for patch_dir in "$component/patches" "${CARAFE_EXTRA_PATCHES_DIR:+$CARAFE_EXTRA_PATCHES_DIR/dxvk}"; do
    [ -n "$patch_dir" ] || continue
    for patch in "$patch_dir"/*.patch; do
        [ -f "$patch" ] || continue
        set -- "$@" "$patch"
    done
done

stamp_inputs=$(sha256sum < "$component/build.sh")
metadata_hash=$(sha256sum < "$component/stage-dxvk.py")
patch_hashes=$(
    for patch do
        hash=$(sha256sum < "$patch") || exit
        printf '%s %s\n' "${patch##*/}" "$hash"
    done
)
stamp=$(printf '%s\n' "$url" "$revision" "$toolchain" "$stamp_inputs" "$metadata_hash" "$patch_hashes" | sha256sum)
stamp=${stamp%% *}

has_stage()
{
    [ -s "$build_dir/system-dxvk.json" ] || return 1
    for system_dir in syswow64 system32; do
        for dll in $dlls; do
            [ -s "$build_dir/stage/switch/wine/drive_c/windows/$system_dir/$dll" ] || return 1
        done
    done
}

if [ -f "$build_dir/.stamp" ] && [ "$(cat "$build_dir/.stamp")" = "$stamp" ] && has_stage; then
    echo "DXVK: already staged"
    exit 0
fi

mkdir -p -- "$build_dir"
build_dir=$(CDPATH= cd -- "$build_dir" && pwd)
source_dir="$build_dir/source"
if [ ! -d "$source_dir/.git" ]; then
    git init -q "$source_dir"
fi
git -C "$source_dir" config core.autocrlf false
git -C "$source_dir" config remote.origin.url "$url"
if ! git -C "$source_dir" cat-file -e "$revision^{commit}" 2>/dev/null; then
    git -C "$source_dir" fetch --depth=1 origin "$revision"
fi
git -C "$source_dir" checkout -q --force --detach "$revision"
git -C "$source_dir" clean -fdxq
git -C "$source_dir" submodule update --init --recursive --depth=1
for patch do
    git -C "$source_dir" apply -- < "$patch"
    echo "DXVK: applied ${patch##*/}"
done

temporary=$(mktemp -d "$build_dir/.build.XXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM

build_architecture()
{
    target="$1"
    cpu_family="$2"
    system_dir="$3"
    arch_build="$temporary/$target"
    destination="$temporary/stage/switch/wine/drive_c/windows/$system_dir"
    mkdir -p "$arch_build" "$destination"
    {
        printf '[binaries]\n'
        for pair in c:clang cpp:clang++ ar:ar strip:strip windres:windres; do
            printf "%s = '%s/%s-w64-mingw32-%s'\n" "${pair%%:*}" "$toolchain" "$target" "${pair#*:}"
        done
        printf '\n[properties]\nneeds_exe_wrapper = true\n\n[host_machine]\n'
        printf "system = 'windows'\ncpu_family = '%s'\ncpu = '%s'\nendian = 'little'\n" "$cpu_family" "$cpu_family"
    } > "$arch_build/cross.txt"

    meson setup "$arch_build" "$source_dir" --cross-file "$arch_build/cross.txt" \
        --buildtype=release --strip --wrap-mode=nodownload -Denable_d3d8=true -Denable_d3d9=true \
        -Denable_d3d10=true -Denable_d3d11=true -Denable_dxgi=true

    set --
    for dll in $dlls; do
        module=${dll%.dll}
        [ "$module" != d3d10core ] || module=d3d10
        set -- "$@" "src/$module/$dll"
    done
    ninja -C "$arch_build" -j "${JOBS:-$(nproc)}" "$@"
    for dll_path do
        cp "$arch_build/$dll_path" "$destination/"
    done
}

build_architecture i686 x86 syswow64
build_architecture x86_64 x86_64 system32
python3 "$component/stage-dxvk.py" "$source_dir" "$temporary"

rm -f -- "$build_dir/.stamp"
rm -rf -- "$build_dir/stage"
mv -- "$temporary/stage" "$build_dir/stage"
mv -- "$temporary/system-dxvk.json" "$build_dir/system-dxvk.json"
printf '%s\n' "$stamp" > "$temporary/.stamp"
mv -- "$temporary/.stamp" "$build_dir/.stamp"
echo "DXVK: staged in $build_dir/stage"
