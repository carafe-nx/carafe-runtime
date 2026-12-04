#!/bin/sh
set -eu

if [ "${CARAFE_ENABLE_DXWRAPPER:-OFF}" != ON ]; then
    echo "dxwrapper: disabled"
    exit 0
fi

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [build-dir]" >&2
    exit 2
fi

component=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$component/revision.txt"

build_dir=${1:-"$component/../../build/dxwrapper"}
export LC_ALL=C
set --
for patch_dir in "$component/patches" "${CARAFE_EXTRA_PATCHES_DIR:+$CARAFE_EXTRA_PATCHES_DIR/dxwrapper}"; do
    [ -n "$patch_dir" ] || continue
    for patch in "$patch_dir"/*.patch; do
        [ -f "$patch" ] || continue
        set -- "$@" "$patch"
    done
done

script_hash=$(sha256sum < "$component/build.sh")
builder_hash=$(sha256sum < "$component/build-dxwrapper.py")
patch_hashes=$(
    for patch do
        hash=$(sha256sum < "$patch") || exit
        printf '%s %s\n' "${patch##*/}" "$hash"
    done
)
stamp=$(printf '%s\n' "$url" "$revision" "$script_hash" "$builder_hash" "$patch_hashes" | sha256sum)
stamp=${stamp%% *}

wine_stage="$build_dir/stage/switch/wine"
system_dir="$wine_stage/drive_c/windows/syswow64"
if [ -f "$build_dir/.stamp" ] && [ "$(cat "$build_dir/.stamp")" = "$stamp" ] &&
    [ -s "$system_dir/ddraw.dll" ] && [ -s "$system_dir/dxwrapper.dll" ] &&
    [ -s "$system_dir/dxwrapper.ini" ] && [ -s "$wine_stage/licenses/dxwrapper.txt" ]; then
    echo "dxwrapper: already staged"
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
git -C "$source_dir" submodule update --init --recursive --depth=1 -- External
for patch do
    git -C "$source_dir" apply -- < "$patch"
    echo "dxwrapper: applied ${patch##*/}"
done

temporary=$(mktemp -d "$build_dir/.build.XXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM
python3 "$component/build-dxwrapper.py" "$source_dir" "$temporary"

rm -f -- "$build_dir/.stamp"
rm -rf -- "$build_dir/stage"
mv -- "$temporary/stage" "$build_dir/stage"
printf '%s\n' "$stamp" > "$temporary/.stamp"
mv -- "$temporary/.stamp" "$build_dir/.stamp"
echo "dxwrapper: staged in $build_dir/stage"
