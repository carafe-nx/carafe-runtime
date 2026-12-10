# Components

`components/` holds build scripts, pinned revisions, and patch series for upstream third-party components. Built-in patches apply in filename order, followed by any extra patches in `${CARAFE_EXTRA_PATCHES_DIR}/<component>/`.

## FEX

Run `components/fex/build.sh <build-root> <staging-directory>` in the Linux Switch build image with Git, CMake, Ninja, and LLVM-MinGW. Set `WINE_NX_LLVM_MINGW` to override `/opt/llvm-mingw` or `JOBS` to override the default of `2` build jobs.

The script fetches the pinned FEX commit and its submodules into `<build-root>/fex`. The unmodified Horizon port and ABI files in `components/fex/horizon/` come from the Autorun commit in `components/fex/revision.txt`. The script applies `horizon/horizon.patch`, `patches/`, and optional `${CARAFE_EXTRA_PATCHES_DIR}/fex/*.patch` in filename order.

The staging directory receives `libwow64fex.dll` (x86 guests) and `libarm64ecfex.dll` (x64 guests). Both are installed into `drive_c/windows/system32/`, and the layout builder refreshes their sizes and SHA-256 hashes in `horizon-dlls/manifest.json`. Matching content-hash stamps skip the rebuild and restage directly.

## DXVK

Run `components/dxvk/build.sh [build-dir]` inside the Linux build environment with Git, Meson, Ninja, Python 3, and LLVM-MinGW (default work directory: `build/dxvk`). `WINE_NX_LLVM_MINGW` overrides `/opt/llvm-mingw` and `JOBS` defaults to `2`.

The script applies built-in patches and `${CARAFE_EXTRA_PATCHES_DIR}/dxvk/` in filename order, owning `source/`, `.stamp`, and `stage/` in its work directory. Its ROMFS fragment installs x86 DLLs into `switch/wine/drive_c/windows/syswow64` and x86-64 DLLs into `switch/wine/drive_c/windows/system32`. `components/dxvk/system-dxvk.json` supplies the version and revision for the runtime manifest, while layout assembly updates the manifest and removes obsolete `drive_c/dxvk` and `drive_c/dxvk64` directories.

## dxwrapper

Run `CARAFE_ENABLE_DXWRAPPER=ON components/dxwrapper/build.sh [build-dir]` inside the Linux dxwrapper build environment with Git, Python 3, Wine, and x86 MSVC/SDK tools (`cl`, `rc`, `lib`, `link`) on `PATH` (default work directory: `build/dxwrapper`, `JOBS` defaults to `2`). When disabled, the script leaves the work directory untouched.

The script applies built-in patches and `${CARAFE_EXTRA_PATCHES_DIR}/dxwrapper/` in filename order, owning `source/`, `.stamp`, and `stage/`. Its ROMFS fragment stages `ddraw.dll`, `dxwrapper.dll`, and the `Dd7to9` configuration under `switch/wine/drive_c/windows/syswow64`, plus the license under `switch/wine/licenses`. Layout assembly updates the runtime manifest.

## Wine Mono

Run `CARAFE_ENABLE_MONO=ON components/mono/build.sh [build-dir]` inside the Linux build environment with `curl`, Python 3, GNU coreutils, and `findutils` (default work directory: `build/mono`). When disabled, the script leaves the work directory untouched.

The script verifies the pinned archive checksum before extracting the Win32/Win64 runtime files and license into `stage/` (alongside the verified archive and `.stamp`). Copy the contents of `stage/` into `out/layout/mono/`.

## Wine PE

Run `components/wine_pe/build.sh <build-root> <staging-directory>` in the Linux Switch build image with Git, GNU Make, and LLVM-MinGW (`WINE_NX_LLVM_MINGW` overrides `/opt/llvm-mingw`, `JOBS` defaults to `2`).

The script fetches the pinned Autorun Wine source into `<build-root>/wine_pe`, applies `patches/*.patch` and optional `${CARAFE_EXTRA_PATCHES_DIR}/wine_pe/*.patch` in filename order, and builds replacement DLLs (configured build and generated headers remain in `<build-root>/wine_pe/obj`).

The staging directory receives 16 DLLs in `aarch64-windows/` (ARM64/ARM64X) and 15 in `i386-windows/` (x86), including all 10 XAudio2 variants sharing the mastering-voice implementation. The layout builder copies the base `switch/` tree from the pinned prebuilt package in `components/wine_pe/revision.txt`, overlays these DLLs into `drive_c/windows/system32/` and `drive_c/windows/syswow64/`, and refreshes their sizes and SHA-256 hashes in `horizon-dlls/manifest.json`. Matching stamps skip rebuilding and restage directly.

## Wine Unix frontend

The Switch-side Wine Unix frontend builds from the same pinned Autorun commit as Wine PE (`components/wine_unix/build.sh`). It generates protocol-963 `wine/server_protocol.h`, `dlls/ntdll/ntsyscalls.h`, `dlls/win32u/win32syscalls.h`, and COM headers in `headers/` (no PE DLLs are built here).

In the pinned Linux runtime Docker image, mount a named volume at `/build` and the repository at `/source` (optionally mount a read-only `carafe` checkout as `CARAFE_SOURCE_DIR`, otherwise the script fetches the pin into a bare Git cache on `/build`):

```sh
CARAFE_SOURCE_DIR=/carafe JOBS=2 bash /source/components/wine_unix/build.sh /build/components
```

The script writes four static archives, generated headers, source snapshot, objects, content-hash `build.stamp`, and `wine_unix_exports.cmake` into `<build-root>/wine_unix/`:

| Archive | Contents |
| --- | --- |
| `libcarafe_wine_ntdll_unix.a` | AArch64 ntdll syscall dispatch, loader, PE loader compatibility, client-side server transport, and Unix adapters (FEX call sites enabled; translator external). |
| `libcarafe_wine_win32u.a` | Win32 syscall dispatch, USER/GDI, software DIB rasterizer, and Wine's winnx image/surface glue. |
| `libcarafe_wine_gpu_unix.a` | `winevulkan` and `opengl32` Unix thunks with native and WoW64 dispatch tables. |
| `libcarafe_wine_crypt32_unix.a` | Reference Switch `crypt32` tables matching `dlls/crypt32/crypt32_private.h` (process attach/detach succeed; remaining entries unimplemented). |

Built-in patches (`0001`–`0076`, audited in [`PATCH-AUDIT.md`](../components/wine_unix/PATCH-AUDIT.md)) and `${CARAFE_EXTRA_PATCHES_DIR}/wine_unix/*.patch` must preserve protocol 963.

When `CARAFE_ENABLE_WINE_UNIX=ON`, CMake links `carafe_wine_unix::frontend` to `carafe-runtime` and `carafe_wine_unix::abi` to `carafe_wine_bridge`. [The Wine bridge](../src/wine_bridge/) routes server transport, VM/synchronization/registry/process lifetime, PE startup/FEX, graphics/windowing/input, and auxiliary DLL Unix-call tables to `src/modules/`. The final link also requires Switch SDK libraries (`libnx`, FreeType, Mesa EGL/NVK).
