#!/bin/sh
set -eu

test_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
output_dir=${1:-"$test_dir/../../out/integration"}

if [ "$#" -gt 1 ]; then
    printf 'Usage: %s [output-directory]\n' "$0" >&2
    exit 2
fi

for compiler in i686-w64-mingw32-clang x86_64-w64-mingw32-clang; do
    if ! command -v "$compiler" >/dev/null 2>&1; then
        printf 'LLVM-MinGW compiler not found: %s\n' "$compiler" >&2
        exit 1
    fi
done

build_test() {
    compiler=$1
    source=$2
    executable=$3
    shift 3
    "$compiler" -std=c11 -O2 -Wall -Wextra -Werror -municode \
        "$test_dir/$source" -o "$executable" "$@"
}

for architecture in x86 x64; do
    case "$architecture" in
        x86) target_compiler=i686-w64-mingw32-clang ;;
        x64) target_compiler=x86_64-w64-mingw32-clang ;;
    esac

    destination="$output_dir/$architecture"
    mkdir -p -- "$destination"
    build_test "$target_compiler" overlapped_pipe_test.c "$destination/overlapped-pipe-test.exe"
    build_test "$target_compiler" guest_process_windows_test.c "$destination/guest-process-windows-test.exe" -luser32
    build_test "$target_compiler" child_working_directory_test.c "$destination/child-working-directory-test.exe"
    build_test "$target_compiler" section_memory_test.c "$destination/section-memory-test.exe"
    build_test "$target_compiler" directory_unicode_test.c "$destination/directory-unicode-test.exe"
    build_test "$target_compiler" copy_identity_test.c "$destination/copy-identity-test.exe"
    build_test "$target_compiler" file_rename_test.c "$destination/file-rename-test.exe"
    build_test "$target_compiler" paint_queue_test.c "$destination/paint-queue-test.exe" -luser32
    build_test "$target_compiler" packaged_font_test.c "$destination/packaged-font-test.exe" -lgdi32
    build_test "$target_compiler" packaged_directory_test.c "$destination/packaged-directory-test.exe"
    build_test "$target_compiler" guest_process_windows_test.c "$destination/guest-window-$architecture.exe" \
        -DGUEST_PROCESS_CHILD -luser32
done

cp -- "$output_dir/x86/guest-window-x86.exe" "$output_dir/x64/"
cp -- "$output_dir/x64/guest-window-x64.exe" "$output_dir/x86/"
printf 'Built Win32 integration tests in %s/{x86,x64}\n' "$output_dir"
