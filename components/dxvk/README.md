# DXVK

Run `components/dxvk/build.sh [build-dir]` inside the Linux build environment with Git,
Meson, Ninja, Python 3 and LLVM-MinGW. The default work directory is `build/dxvk`.
`WINE_NX_LLVM_MINGW` overrides `/opt/llvm-mingw` and `JOBS` defaults to 2.

The script applies built-in patches in filename order, then patches from
`${CARAFE_EXTRA_PATCHES_DIR}/dxvk` in filename order. It owns `source/`, `.stamp` and
`stage/` in its work directory. Its ROMFS fragment installs the x86 DLLs into
`switch/wine/drive_c/windows/syswow64` and the x86-64 DLLs into
`switch/wine/drive_c/windows/system32`. The adjacent `system-dxvk.json` supplies
the version and revision for the runtime build manifest. Layout assembly owns the runtime
manifest updates and removal of the obsolete `drive_c/dxvk` and `drive_c/dxvk64` directories.
