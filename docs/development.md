# Development & Building

## Build environment

All Switch runtime artifacts build inside Linux Docker containers (`docker/`).
- Keep build trees (`build/`) in a **named Linux Docker volume** rather than a Windows NTFS
  bind-mount to avoid 5-15x I/O slowdown on Windows hosts.
- Use content-hash stamp files for `components/` (`fex`, `dxvk`, `dxwrapper`, `wine_pe`) so
  unchanged upstream components are not reconfigured or rebuilt on incremental runs.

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

The build preserves the layout and archive formats used by `carafe` and
`carafe-lab`. The loader accepts the legacy runtime name in `carafe/argv`.
Symbolization tools should use the renamed ELF.

- `out/layout/` — ready-to-pack NSP runtime tree:
  - `exefs/` (`main`, `main.npdm`)
  - `romfs/` (`switch/wine/carafe-runtime.nro`, system DLLs, DXVK, dxwrapper, fonts, loading assets)
  - `control/`, `logo/` (default Switch icon and logo)
  - `mono/` (optional Wine Mono archive)
- `out/symbols/` — `carafe-runtime.elf` with debug symbols (never packed into NSP; used on PC
  and in `Carafe Lab` to symbolize crash addresses).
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

## Testing strategy

1. **Host unit tests (`tests/unit/`):** compile core and individual C modules natively on Linux
   (fast feedback in seconds; no emulator required).
2. **Boundary check:** verify no module includes another module's `internal/` headers and no
   added `.c` lines contain inline comments.
3. **Runtime tests in `Carafe Lab`:** run Win32 integration tests (`overlapped_pipe_test`,
   `guest_process_windows_test`) and `Carafe Probe` (x86 & x64) against the built `layout/`
   before merging changes.

## Migration discipline (from `autorun`)

When moving code out of `autorun` into `carafe-runtime`:
1. Move behavior **1-to-1 first** into the target module and verify zero regressions in
   `Carafe Lab` and `Carafe Probe`.
2. Optimize or rewrite a module's internals only in a separate, focused step after its
   boundaries and tests are in place.
