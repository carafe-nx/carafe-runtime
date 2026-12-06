# Wine PE

Run `components/wine_pe/build.sh <build-root> <staging-directory>` in the
Linux Switch build image with Git, GNU Make, and LLVM-MinGW. Set
`WINE_NX_LLVM_MINGW` to override `/opt/llvm-mingw` or `JOBS` to override the
default of two build jobs.

The script fetches the pinned Autorun Wine source into `<build-root>/wine_pe`,
applies `patches/*.patch` and then optional
`$CARAFE_EXTRA_PATCHES_DIR/wine_pe/*.patch`, each in filename order, and builds
the replacement DLLs from that patched tree. The configured PE build and its
generated headers remain in `<build-root>/wine_pe/obj`.

The staging directory receives sixteen DLLs in `aarch64-windows/` (ARM64/ARM64X)
and fifteen in `i386-windows/` (x86), including all ten XAudio2 variants that
share the mastering-voice implementation. The pinned prebuilt package in
`revision.txt` supplies the base `switch/` tree. The layout builder copies
that tree first, then overlays these DLLs into `drive_c/windows/system32/`
and `drive_c/windows/syswow64/` respectively and refreshes the replaced files'
sizes and SHA-256 hashes in `horizon-dlls/manifest.json`. A matching input
stamp skips the build and can restage the DLLs into a fresh staging directory.
