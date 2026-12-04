# Carafe Runtime

Modular Windows compatibility runtime for Nintendo Switch (Horizon OS), built as a clean,
extensible C11 modular monolith with a stable C ABI (ready for incremental Rust modules).

`carafe-runtime` owns everything that runs on the Switch inside an NSP: the Horizon OS runtime
core, Wine bridge, CPU translation integration (FEX), Vulkan/GPU integration (Mesa NVK/NAK,
DXVK, dxwrapper), and optional Carafe extensions (`loader`, `config`, `overlay`, `orchestrator`).
The desktop application and NSP packer live in `carafe`.

## Architecture at a glance

- **Explicit entry point:** `src/main.c` creates the runtime, discovers built-in and external
  modules, resolves dependencies, and transfers control to Wine.
- **Modular monolith (`src/modules/`):** independent subsystems (`memory`, `processes`,
  `synchronization`, `named_pipes`, `async_io`, `file_system`, `networking`, `windowing`,
  `registry`, `audio`, `logging`, `translation`, `graphics`) with strict `public/` vs `internal/`
  boundaries.
- **Two execution paths:**
  - `server_bus` (`O(1)` opcode dispatch table) for OS object operations (`CreateProcess`,
    `CreateFile`, `CreateNamedPipe`, `CreateWindow`, waits).
  - `hot_path` (direct function pointers, zero dispatch overhead) for graphics, FEX JIT,
    memory allocation, and fast synchronization.
- **Lean by design:** no Autorun UI launcher, no SDL2/SDL2_ttf, no Box64, no USB storage driver.

## Build-time extensions and external modules

Carafe-specific features live in `src/extensions/` and are enabled with CMake options (disabled
by default for minimal standalone runtime builds):

- `-DCARAFE_ENABLE_LOADER=ON|OFF`
- `-DCARAFE_ENABLE_CONFIG=ON|OFF`
- `-DCARAFE_ENABLE_OVERLAY=ON|OFF`
- `-DCARAFE_ENABLE_ORCHESTRATOR=ON|OFF`
- `-DCARAFE_ENABLE_DXWRAPPER=ON|OFF`
- `-DCARAFE_ENABLE_MONO=ON|OFF`

External developers can extend the runtime without forking `carafe-runtime`:

- `-DCARAFE_EXTERNAL_MODULES_DIR=/path/to/modules` — auto-discovers and links external modules
  implementing `RuntimeModule` (`CARAFE_REGISTER_MODULE`).
- `-DCARAFE_EXTRA_PATCHES_DIR=/path/to/patches` — applies additional component patches on top
  of `components/<name>/patches/`.

## Documentation

- [AGENTS.md](AGENTS.md) — engineering rules and workflow for contributors and agents.
- [docs/architecture.md](docs/architecture.md) — system structure, call paths, and scope.
- [docs/module-contract.md](docs/module-contract.md) — `RuntimeModule` contract and external SDK.
- [docs/development.md](docs/development.md) — Docker build, outputs (`layout/`, `symbols/`), and testing.

## Licensing

`carafe-runtime` is licensed under **GPL-3.0-or-later** (matching `carafe`), while third-party
and bridged components retain their own licenses:

| Component | License |
|---|---|
| `carafe-runtime` (`src/core/`, `src/modules/`, `src/extensions/`) | GPL-3.0-or-later |
| `src/wine_bridge/` (our Wine adapter layer) & Wine-derived files | LGPL-2.1-or-later |
| `FEX` (external component) | MIT |
| `DXVK`, `dxwrapper` (external components) | Zlib |
| `nx-hbloader` (`loader/`) | ISC |
| `Mesa NVK/NAK` (external component) | MIT |
