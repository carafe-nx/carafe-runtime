# dxwrapper

Run `CARAFE_ENABLE_DXWRAPPER=ON components/dxwrapper/build.sh [build-dir]` inside the Linux
dxwrapper build environment with Git, Python 3, Wine and x86 MSVC and SDK tools on `PATH`
(`cl`, `rc`, `lib`, `link`). The default work directory is `build/dxwrapper`.
`JOBS` defaults to 2. When disabled, the script leaves the work directory untouched.

The script applies built-in patches in filename order, then patches from
`${CARAFE_EXTRA_PATCHES_DIR}/dxwrapper` in filename order. It owns `source/`, `.stamp`
and `stage/` in its work directory. Its ROMFS fragment contains `ddraw.dll`,
`dxwrapper.dll` and the `Dd7to9` configuration under `switch/wine/drive_c/windows/syswow64`,
and the license under `switch/wine/licenses`. Layout assembly owns the runtime manifest updates.
