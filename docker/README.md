# Switch build

Run the build from this checkout using Docker in Linux container mode and Python 3.9 or later.
If the Carafe desktop checkout is not a sibling named `carafe`, set `CARAFE_SOURCE_DIR`
to its absolute path. Only its Switch artwork and loading fonts are mounted, both read-only.

```powershell
$env:CARAFE_SOURCE_DIR = 'D:/path/to/carafe'
./scripts/build-docker.ps1 -DCARAFE_ENABLE_LOADER=ON -DCARAFE_ENABLE_MONO=ON
```

```sh
CARAFE_SOURCE_DIR=/path/to/carafe ./scripts/build-docker.sh \
    -DCARAFE_ENABLE_LOADER=ON -DCARAFE_ENABLE_MONO=ON
```

The scripts accept the `CARAFE_ENABLE_*` switches from the development guide
and `-DCARAFE_EXTERNAL_MODULES_DIR=...` and `-DCARAFE_EXTRA_PATCHES_DIR=...`.
External directories are copied into the build volume before compilation. Extra patches
are placed in directories named for the component and run after its built-in patches.
The pinned Linux Switch image provides devkitA64 and libnx. The optional dxwrapper
build runs separately in the pinned MSVC-on-Wine environment.

`carafe-runtime-build` is the named Docker volume mounted at `/build`. It stores
the source snapshot, native object files and the component build trees, so subsequent
runs reuse the content-hash stamps without compiling on a Windows bind mount.
`JOBS` defaults to two.

A successful build publishes `out/layout/`, `out/symbols/wine-nx-runtime.elf` and
`out/carafe-runtime.bin` (the desktop `CRFRUN01` archive). Enable the loader for an
NSP-ready ExeFS and Wine Mono if the archive must support .NET games. The layout and
archive format do not establish that the Wine bridge is usable on hardware.
