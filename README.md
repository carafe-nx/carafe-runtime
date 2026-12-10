<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/github/banner-dark.png">
  <img src="assets/github/banner-light.png" alt="Carafe" width="447">
</picture>

**Windows compatibility runtime for Nintendo Switch**

[![Release](https://img.shields.io/github/v/release/carafe-nx/carafe-runtime?include_prereleases&label=release)](https://github.com/carafe-nx/carafe-runtime/releases)
[![License](https://img.shields.io/github/license/carafe-nx/carafe-runtime)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-E60012?logo=nintendoswitch&logoColor=white)](docs/development.md)

[![C11](https://img.shields.io/badge/C11-00599C?logo=c&logoColor=white)](CMakeLists.txt)
[![Wine](https://img.shields.io/badge/Wine-11.18-800000?logo=wine&logoColor=white)](https://www.winehq.org)
[![FEX](https://img.shields.io/badge/FEX-x86%2Fx64%20JIT-1F2937)](docs/components.md#fex)
[![DXVK](https://img.shields.io/badge/DXVK-Vulkan-AC162C)](docs/components.md#dxvk)
[![Docker](https://img.shields.io/badge/Docker-2496ED?logo=docker&logoColor=white)](docs/development.md#docker-build)

</div>

`carafe-runtime` owns everything that runs inside an NSP on Nintendo Switch (Horizon OS): the Horizon OS compatibility layer, the Wine bridge, CPU translation (FEX), the Vulkan/GPU stack (Mesa NVK/NAK, DXVK, dxwrapper), the loader, and the in-game overlay.

Built on the implementation of [Autorun](https://github.com/autorunhq/autorun).

The desktop app and NSP packer live in [Carafe](https://github.com/carafe-nx/carafe).

## How it works

- **Core and subsystems (`src/core/`, `src/modules/`):** memory, processes and threads, synchronization, filesystem (with SD/RomFS/Save caching), networking, registry, audio, graphics, windowing and input, logging, and FEX integration.
- **Wine bridge (`src/wine_bridge/`):** connects Wine server requests and Unix call tables to the Switch runtime layer.
- **Carafe extensions (`src/extensions/`):**
  - `loader` — title startup and launch arguments;
  - `config` — loading and saving per-title settings (`carafe.json`);
  - `overlay` — loading screen, frame counter (HUD), in-game settings menu, and on-screen keyboard;
  - `orchestrator` — Switch core placement and thread priority management.
- **Components (`components/`, `loader/`):** patches and build recipes for Wine, FEX, DXVK, dxwrapper, Wine Mono, and the `nx-hbloader`-based loader.

## Build options and external modules

Carafe-specific features live in `src/extensions/` and are toggled via CMake options (off by default for minimal standalone builds):

- `-DCARAFE_ENABLE_LOADER=ON|OFF` — Carafe loader integration
- `-DCARAFE_ENABLE_CONFIG=ON|OFF` — `carafe.json` configuration support
- `-DCARAFE_ENABLE_OVERLAY=ON|OFF` — overlay, HUD, and Switch settings menu
- `-DCARAFE_ENABLE_ORCHESTRATOR=ON|OFF` — thread core placement and priorities
- `-DCARAFE_ENABLE_DXWRAPPER=ON|OFF` — dxwrapper support
- `-DCARAFE_ENABLE_MONO=ON|OFF` — Wine Mono support

External modules and component patches can be added without forking `carafe-runtime`:

- `-DCARAFE_EXTERNAL_MODULES_DIR=/path/to/modules` — auto-discovers and links external `RuntimeModule` implementations (`CARAFE_REGISTER_MODULE`).
- `-DCARAFE_EXTRA_PATCHES_DIR=/path/to/patches` — applies additional component patches on top of `components/<name>/patches/`.

## Documentation

- [AGENTS.md](AGENTS.md) — engineering rules and workflow for contributors and agents.
- [docs/architecture.md](docs/architecture.md) — system structure, call paths, and module scope.
- [docs/module-contract.md](docs/module-contract.md) — `RuntimeModule` contract and external SDK.
- [docs/development.md](docs/development.md) — Docker build, outputs (`out/layout/`, `out/symbols/`, `out/carafe-runtime.bin`), and testing.
- [docs/components.md](docs/components.md) — upstream component builds, patches, and staging (FEX, DXVK, dxwrapper, Mono, Wine PE, Wine Unix).

## Licensing

`carafe-runtime` is licensed under **GPL-3.0-or-later** (matching [Carafe](https://github.com/carafe-nx/carafe)), while third-party components retain their own licenses:

| Component | License |
|---|---|
| `Wine` | LGPL-2.1-or-later |
| `FEX` | MIT |
| `DXVK` | Zlib |
| `dxwrapper` | Zlib |
| `nx-hbloader` | ISC |
| `Mesa NVK/NAK` | MIT |
