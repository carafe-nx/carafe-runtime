# FEX

Run `components/fex/build.sh <build-root> <staging-directory>` in the Linux
Switch build image with Git, CMake, Ninja, and LLVM-MinGW. Set
`WINE_NX_LLVM_MINGW` to override `/opt/llvm-mingw` or `JOBS` to override the
default of two build jobs.

The script fetches the pinned FEX commit and its build submodules into
`<build-root>/fex`. The unmodified Horizon port and ABI files in `horizon/`
come from the Autorun commit in `revision.txt`. The script applies
`horizon/horizon.patch`, the Carafe patches in `patches/`, and then optional
`$CARAFE_EXTRA_PATCHES_DIR/fex/*.patch`. Each patch series is applied in
filename order.

The staging directory receives `libwow64fex.dll` for x86 guests and
`libarm64ecfex.dll` for x64 guests on Switch. Both go in the assembled
Wine `drive_c/windows/system32/` tree. The layout builder must refresh
their sizes and SHA-256 hashes in the assembled `horizon-dlls/manifest.json`.
A matching input stamp skips the build and can restage the DLLs into a
fresh staging directory.
