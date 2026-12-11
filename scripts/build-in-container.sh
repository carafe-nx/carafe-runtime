#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
export JOBS=${JOBS:-$(nproc)}

phase=$1
workspace=$2
image=$3
dxwrapper_image=${4:-}
[[ $workspace =~ ^[0-9a-f]{64}$ && $image =~ ^[0-9a-f]{64}$ ]]
[[ -z $dxwrapper_image || $dxwrapper_image =~ ^[0-9a-f]{64}$ ]]

state=/build/workspaces/$workspace
source_tree=$state/source
cache=$state/cache/$image
component_cache=$cache/components
mkdir -p "$source_tree" "$component_cache"
exec 7>"$state/.lock"
flock 7

rsync -a --checksum --delete --exclude=.git --exclude=/out --exclude=/build --exclude=.cache \
    /source/ "$source_tree/"

cmake_arguments=()
for input in modules patches; do
    case $input in
        modules) option=CARAFE_EXTERNAL_MODULES_DIR ;;
        patches) option=CARAFE_EXTRA_PATCHES_DIR ;;
    esac
    copied=
    if [[ -d /input/$input ]]; then
        copied=$state/input/$input
        mkdir -p "$copied"
        rsync -a --checksum --delete --exclude=.git /input/"$input"/ "$copied/"
    fi
    export "$option=$copied"
    cmake_arguments+=("-D$option=$copied")
done

cd "$source_tree"
dxwrapper_cache() {
    local key
    key=$(printf '%s\n' "$workspace" "$1" | sha256sum)
    printf '/build/dxwrapper/%s\n' "${key%% *}"
}

if [[ $phase == dxwrapper ]]; then
    bash components/dxwrapper/build.sh "$(dxwrapper_cache "$image")"
    exit
fi
[[ $phase == runtime ]]

for feature in LOADER CONFIG OVERLAY ORCHESTRATOR DXWRAPPER MONO WINE_UNIX; do
    option=CARAFE_ENABLE_$feature
    cmake_arguments+=("-D$option=${!option:-OFF}")
done

cmake_build=$cache/cmake
if [[ ${CARAFE_ENABLE_WINE_UNIX:-OFF} == ON ]]; then
    bash components/wine_unix/build.sh "$component_cache"
    cmake_arguments+=("-DCARAFE_WINE_UNIX_DIR=$component_cache/wine_unix")
fi
if [[ ${CARAFE_ENABLE_LOADER:-OFF} == ON ]]; then
    cmake_arguments+=("-DCARAFE_LOADER_LAYOUT_DIR=$cmake_build/loader-layout")
fi
cmake -S . -B "$cmake_build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$source_tree/cmake/switch-aarch64.cmake" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCARAFE_HOST_TESTS=OFF "${cmake_arguments[@]}"
if [[ ! -f src/main.c ]]; then
    printf 'Switch runtime entry point is not migrated yet (missing src/main.c).\n' >&2
    exit 1
fi
cmake --build "$cmake_build" --parallel "$JOBS"

pending=$(mktemp -d "$cache/.output.XXXXXX")
trap 'rm -rf -- "$pending"' EXIT
cmake --install "$cmake_build" --prefix "$pending"

bash components/wine_pe/build.sh "$component_cache" "$pending/wine-pe"
bash components/fex/build.sh "$component_cache" "$pending/fex"
bash components/dxvk/build.sh "$component_cache/dxvk"
if [[ ${CARAFE_ENABLE_MONO:-OFF} == ON ]]; then
    bash components/mono/build.sh "$component_cache/mono"
fi

source components/wine_pe/revision.txt
[[ $PREBUILT_REVISION =~ ^[0-9a-f]{40}$ ]]
base=$component_cache/horizon-dlls/$PREBUILT_REVISION
mkdir -p "$base"
if [[ ! -s $base/$PREBUILT_MANIFEST ]]; then
    git init --bare -q "$base/git"
    if ! git --git-dir="$base/git" cat-file -e "$PREBUILT_REVISION^{commit}" 2>/dev/null; then
        git --git-dir="$base/git" fetch --depth=1 "$PREBUILT_URL" "$PREBUILT_REVISION"
    fi
    git --git-dir="$base/git" archive "$PREBUILT_REVISION" "$PREBUILT_PATH" | tar -x -C "$base"
fi

layout_arguments=()
if [[ ${CARAFE_ENABLE_LOADER:-OFF} == ON ]]; then
    layout_arguments+=(--loader "$cmake_build/loader-layout/exefs")
fi
if [[ ${CARAFE_ENABLE_DXWRAPPER:-OFF} == ON ]]; then
    [[ -n $dxwrapper_image ]]
    layout_arguments+=(--dxwrapper "$(dxwrapper_cache "$dxwrapper_image")/stage")
fi
if [[ ${CARAFE_ENABLE_MONO:-OFF} == ON ]]; then
    layout_arguments+=(--mono "$component_cache/mono/stage")
fi
python3 scripts/stage-runtime.py "$pending" /output "$base/$PREBUILT_PATH" \
    "$component_cache/wine_pe/source" "$REVISION" /input/switch-art /input/overlay-fonts "$component_cache/dxvk" \
    "${layout_arguments[@]}"
