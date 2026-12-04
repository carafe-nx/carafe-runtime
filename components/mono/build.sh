#!/bin/sh
set -eu

if [ "${CARAFE_ENABLE_MONO:-OFF}" != ON ]; then
    echo "Wine Mono: disabled"
    exit 0
fi

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [build-dir]" >&2
    exit 2
fi

component=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$component/revision.txt"

build_dir=${1:-"$component/../../build/mono"}
archive="$build_dir/wine-mono-$version-arm64.tar.xz"
export LC_ALL=C

file_hash()
{
    checksum=$(sha256sum < "$1") || return 1
    printf '%s\n' "${checksum%% *}"
}

stage_inventory_hash()
(
    CDPATH= cd -- "$1" || exit 1
    inventory=$(find . -type f -printf '%p %s\n') || exit 1
    printf '%s\n' "$inventory" | sort | sha256sum
)

stamp_inputs=$(sha256sum "$component/build.sh" "$component/stage-mono.py" "$component/WineMono.txt")
stamp=$(printf '%s\n' "$version" "$url" "$sha256" "$stamp_inputs" | sha256sum)
if [ -d "$build_dir/stage" ] && [ -f "$build_dir/.stamp" ] &&
    inventory_hash=$(stage_inventory_hash "$build_dir/stage") &&
    [ "$(cat "$build_dir/.stamp")" = "$(printf '%s\n%s\n' "$stamp" "$inventory_hash")" ]; then
    echo "Wine Mono $version: already staged"
    exit 0
fi

mkdir -p -- "$build_dir"
temporary=$(mktemp -d "$build_dir/.build.XXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM

if [ ! -f "$archive" ] || [ "$(file_hash "$archive")" != "$sha256" ]; then
    curl --fail --location --retry 3 --output "$temporary/archive.tar.xz" "$url"
    if [ "$(file_hash "$temporary/archive.tar.xz")" != "$sha256" ]; then
        echo "Wine Mono $version: archive checksum mismatch" >&2
        exit 1
    fi
    mv -- "$temporary/archive.tar.xz" "$archive"
fi

python3 "$component/stage-mono.py" "$archive" "$temporary/stage" "$version"
inventory_hash=$(stage_inventory_hash "$temporary/stage")
printf '%s\n%s\n' "$stamp" "$inventory_hash" > "$temporary/.stamp"
rm -f -- "$build_dir/.stamp"
rm -rf -- "$build_dir/stage"
mv -- "$temporary/stage" "$build_dir/stage"
mv -- "$temporary/.stamp" "$build_dir/.stamp"
echo "Wine Mono $version: staged in $build_dir/stage"
