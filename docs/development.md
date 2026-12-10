# Development & Building

## Build environment

All Switch runtime artifacts build inside Linux Docker containers (`docker/`).
- Keep build trees (`build/`) in a **named Linux Docker volume** (`carafe-runtime-build`
  mounted at `/build`) rather than a Windows NTFS bind-mount to avoid 5-15x I/O slowdown
  on Windows hosts.
- Use content-hash stamp files for `components/` (`fex`, `dxvk`, `dxwrapper`, `wine_pe`,
  `wine_unix`) so unchanged upstream components are not reconfigured or rebuilt on
  incremental runs.

## Docker build

Run the build from the repository root using Docker in Linux container mode and Python 3.9+.
If the `carafe` desktop checkout is not a sibling named `carafe`, set `CARAFE_SOURCE_DIR`
to its absolute path (only Switch artwork and loading fonts are mounted read-only):

```powershell
$env:CARAFE_SOURCE_DIR = '/path/to/carafe'
./scripts/build-docker.ps1 -DCARAFE_ENABLE_LOADER=ON -DCARAFE_ENABLE_MONO=ON
```

```sh
CARAFE_SOURCE_DIR=/path/to/carafe ./scripts/build-docker.sh \
    -DCARAFE_ENABLE_LOADER=ON -DCARAFE_ENABLE_MONO=ON
```

The scripts accept all `CARAFE_ENABLE_*`, `-DCARAFE_EXTERNAL_MODULES_DIR=...`, and
`-DCARAFE_EXTRA_PATCHES_DIR=...` flags. External directories are copied into the `/build`
volume before compilation; extra patches live in subdirectories named after the component
and run after built-in patches. The pinned Linux Switch image provides devkitA64 and libnx,
the optional `dxwrapper` build runs in the pinned MSVC-on-Wine environment, and `JOBS`
defaults to `2`. Enable `CARAFE_ENABLE_LOADER=ON` for an NSP-ready ExeFS and
`CARAFE_ENABLE_MONO=ON` to support `.NET` games.

## Build flags

Optional Carafe extensions are disabled by default for minimal standalone builds and enabled
explicitly for Carafe releases:

| CMake option | Default | Purpose |
|---|---|---|
| `CARAFE_ENABLE_LOADER` | `OFF` | Build `loader/` (`exefs/main`, `main.npdm`) |
| `CARAFE_ENABLE_CONFIG` | `OFF` | Enable `carafe.json` runtime configuration |
| `CARAFE_ENABLE_OVERLAY` | `OFF` | Enable `romfs`/`sdmc`/saves filesystem overlay |
| `CARAFE_ENABLE_ORCHESTRATOR` | `OFF` | Enable 4-core Cortex-A57 thread placement |
| `CARAFE_ENABLE_DXWRAPPER` | `OFF` | Bundle `dxwrapper` for DirectDraw / D3D1-7 |
| `CARAFE_ENABLE_MONO` | `OFF` | Stage Wine Mono for `.NET` games |
| `CARAFE_ENABLE_WINE_UNIX` | `OFF` | Link the pinned Switch Wine Unix frontend and enable PE startup |
| `CARAFE_EXTERNAL_MODULES_DIR` | `""` | Directory of external modules to auto-link |
| `CARAFE_EXTRA_PATCHES_DIR` | `""` | Extra component patches applied after built-in ones |

Switch builds with `CARAFE_ENABLE_ORCHESTRATOR=ON` balance threads by default. Set
`"options": {"orchestrator": "0"}` in `carafe.json` to disable placement for a title.

The frontend passes the FEX defaults to both the host and guest environments.
For example, `"options": {"fex-tso": "1"}` enables TSO for a title.
A raw `FEX_` option takes precedence over its catalog alias, and an entry in
`environment` takes precedence over both. Wide-host caches default to enabled
when the host address space extends beyond 4 GiB.

## Output artifacts

The build preserves the layout and archive formats used by `carafe`. The loader
accepts the legacy runtime name in `carafe/argv`.
Symbolization tools should use the renamed ELF.

- `out/layout/` — ready-to-pack NSP runtime tree:
  - `exefs/` (`main`, `main.npdm`)
  - `romfs/` (`switch/wine/carafe-runtime.nro`, system DLLs, DXVK, dxwrapper, fonts, loading assets)
  - `control/`, `logo/` (default Switch icon and logo)
  - `mono/` (optional Wine Mono archive)
- `out/symbols/` — `carafe-runtime.elf` with debug symbols (never packed into NSP; used on PC
  to symbolize crash addresses).
- `out/carafe-runtime.bin` — packed runtime archive consumed by the desktop `carafe` app.

With Wine Unix enabled, the Switch runtime takes the executable and arguments from the loader
or `romfs:/carafe/carafe.json`. A standalone launch can also use `carafe.json` in its working
directory. The startup path writes its runtime log to
`sdmc:/switch/carafe/<title-id>/logs/carafe-runtime.log` when Horizon reports a title ID.
Without a title ID it uses `sdmc:/switch/wine/logs/carafe-runtime.log`.
On startup, the runtime moves the last launch's log to `carafe-runtime.prev.log`
in the same directory before opening a fresh log. Setting `"debug": {"verbose": true}` in
`carafe.json` includes PE loader traces tagged `[NXLDR]`, `[NXDELAY]` and `[TR]`.
The Switch CMake build writes `carafe-runtime.map` alongside its ELF in the build volume.

Registry trial snapshots are written to NAND `save:/`. The old SD-card rollback file is
read only as a migration fallback. If it cannot be accessed, new trials still use NAND,
and a completed NAND rollback cannot be replayed from an obsolete SD file.

## NSP entry loader

`loader/` builds the Switch NSP entry binary (`out/layout/exefs/main` and
`out/layout/exefs/main.npdm`) using the unmodified ISC trampoline from `nx-hbloader`. It
launches `romfs:/switch/wine/carafe-runtime.nro` (and resolves the legacy
`sdmc:/switch/wine/wine-nx-runtime.nro` path in `romfs:/carafe/argv` without altering game
arguments).

To build standalone inside the devkitPro container with devkitA64, libnx, `elf2nso`, and
`npdmtool`:

```sh
cmake -S loader -B out -G Ninja -DCARAFE_ENABLE_LOADER=ON
cmake --build out --target carafe_loader
```

- `CARAFE_LOADER_LAYOUT_DIR` sets the layout staging directory when included via
  `add_subdirectory(loader)`.
- `CARAFE_LOADER_TITLE_ID` defaults to `055d76078fd54000`.
- `CARAFE_LOADER_ADDRESS_SPACE` defaults to `39` (set to `32` for a 32-bit layout without
  an alias region).
- Icon, logo, and startup animation are staged by `carafe` as layout assets rather than
  loader inputs.

## Testing strategy

1. **Host unit tests (`tests/unit/`):** compile core and individual C modules natively on Linux
   (fast feedback in seconds; no emulator required).
2. **Boundary check:** verify no module includes another module's `internal/` headers and no
   added `.c` lines contain inline comments.
3. **Host logging regression (`tests/integration/log_budget_test.py`):** links the production
   logging module, fills both sinks under the default budget, and checks sink sizes, overflow
   markers, reserved urgent space, and final lifecycle records (requires Python, CMake, a
   native C compiler, and ~512 MiB of temporary disk space):

   ```sh
   docker run --rm --pull=never --mount "type=bind,source=${PWD},target=/work,readonly" --entrypoint python3 carafe-runtime-build:runtime /work/tests/integration/log_budget_test.py
   ```

4. **FEX lookup-cache lifetime regression (`tests/integration/check-fex-lookup-lifetime.sh`):**
   in the ARM64 Docker build image, pass the prepared FEX source from
   `components/fex/build.sh` and a separate native build directory (`JOBS` defaults to `2`):

   ```sh
   bash tests/integration/check-fex-lookup-lifetime.sh "$fex_source" "$fex_host_build"
   ```

5. **Win32 guest integration tests (`tests/integration/`):** standalone guest executables
   built with LLVM-MinGW (`-std=c11 -Wall -Wextra -Werror`) into `out/integration/x86/` and
   `out/integration/x64/` (pass a container-side output directory as the sole argument to
   override):

   ```sh
   docker run --rm --pull=never --mount "type=bind,source=${PWD},target=/work" --entrypoint sh carafe-runtime-build:runtime /work/tests/integration/build-win32-tests.sh
   ```

   Run every test in both x86 and x64 in `Carafe Lab` (select executable and architecture
   explicitly; exit code `0` means pass):
   - For `guest-process-windows-test.exe`, keep both child executables next to each parent
     (do not launch children directly; defaults to 6 repeats, accepts 1–256).
   - For `packaged-font-test.exe`, place a valid TrueType font next to the executable as
     `packaged-font.ttf` before packing (no writable overlay copy masking it).
   - For `packaged-directory-test.exe`, include `packaged-directory/marker.txt` next to the
     executable with a fresh writable overlay.

   | Executable | Coverage | Result |
   | --- | --- | --- |
   | `overlapped-pipe-test.exe` | Preconnected and pending listen, isolated read cancellation, event selection, async byte delivery, and peer closure. | `C:\cara137-pipe-result.txt` or stderr |
   | `guest-process-windows-test.exe` | Repeated x86 and x64 child startup and `CreateWindowExW` in parent and children. | `C:\guest-window-results.txt` or stderr |
   | `child-working-directory-test.exe` | Startup with an explicit working directory without trailing separator and relative file open. | stdout or stderr |
   | `section-memory-test.exe` | Anonymous commit/decommit, shared sections across backing boundary, failed fixed-address mapping and reuse, surviving views, file-backed writeback/teardown. | stdout or stderr |
   | `directory-unicode-test.exe` | Case-insensitive UTF-16 names, supplementary characters, wildcard enumeration, independent cursors, restart, short native directory reply. | stdout or stderr |
   | `copy-identity-test.exe` | Distinct-file copy and exact or case/path-aliased self-copy without data loss. | stdout or stderr |
   | `file-rename-test.exe` | Move to a new name, reject collision without replacement, replace file preserving source contents. | stdout or stderr |
   | `paint-queue-test.exe` | Paint delivery for a second window while the first is pending, queue ownership, nonremoving peek, validation, and show-triggered paint. | stdout or stderr |
   | `packaged-font-test.exe` | Registers a private Win32 font stored in the read-only game package. | Exit code or stderr |
   | `packaged-directory-test.exe` | Rejects creating an existing packaged directory and checks its files remain enumerable. | Exit code or stderr |

6. **Live verification in `Carafe Lab`:** also run `Carafe Probe` (x86 & x64) against the
   built `layout/` before merging changes.

## Migration discipline (from `autorun`)

When moving code out of `autorun` into `carafe-runtime`:
1. Move behavior **1-to-1 first** into the target module and verify zero regressions in
   `Carafe Lab` and `Carafe Probe`.
2. Optimize or rewrite a module's internals only in a separate, focused step after its
   boundaries and tests are in place.
