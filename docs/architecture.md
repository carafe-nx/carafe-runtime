# Architecture

`carafe-runtime` is a **modular monolith in C11** with an explicit entry point, isolated
subsystems, and a thin bridge to Wine.

## Repository layout

```text
carafe-runtime/
├── src/
│   ├── main.c                   # Explicit entry point: boot, module discovery, start
│   ├── core/                    # Minimal kernel glue
│   │   ├── runtime.h / .c       # Lifecycle: init -> register -> start -> shutdown
│   │   ├── module.h             # RuntimeModule contract & CARAFE_REGISTER_MODULE macro
│   │   ├── server_bus.h / .c    # O(1) opcode dispatch table + handle/object registry
│   │   └── hot_path.h           # Direct function-pointer table for hot paths
│   │
│   ├── modules/                 # Mandatory runtime modules (uniform contract)
│   │   ├── memory/              # Virtual memory, sections, native_heap, low_window
│   │   ├── processes/           # Guest processes, threads, TEB/PEB, handle inheritance
│   │   ├── synchronization/     # Event, Mutex, Semaphore, Futex, waits
│   │   ├── named_pipes/         # Named & anonymous pipes (including OVERLAPPED)
│   │   ├── async_io/            # Async operation queue & completion signaling
│   │   ├── file_system/         # Files, directories, locks, Windows <-> Switch paths
│   │   ├── networking/          # Sockets (AFD / NSI / bsd:u)
│   │   ├── windowing/           # Desktops, window stations, winnx, input, compositor
│   │   ├── registry/            # Windows registry
│   │   ├── audio/               # Switch audio backend
│   │   ├── logging/             # Bounded runtime logging (512 MiB budget)
│   │   ├── translation/         # FEX integration (WoW64 x86 + ARM64EC x64, exceptions)
│   │   └── graphics/            # Mesa NVK/NAK integration & shader cache
│   │
│   ├── extensions/              # Optional Carafe modules (CMake build flags)
│   │   ├── config/              # carafe.json parsing
│   │   ├── overlay/             # romfs / sdmc / saves filesystem overlay
│   │   └── orchestrator/        # 4-core Cortex-A57 thread placement
│   │
│   └── wine_bridge/             # Thin adapter redirecting Wine calls into core/
│
├── loader/                      # Separate NSP entry binary (nx-hbloader)
├── components/                  # Upstream components: revision.txt, patches/, build.sh
│   ├── fex/
│   ├── dxvk/
│   ├── dxwrapper/
│   ├── wine_pe/
│   └── mono/
├── tests/                       # Host unit tests & Win32 integration tests for Lab
└── docker/                      # Reproducible container build definitions
```

## Two execution lines

1. **Server bus (`src/core/server_bus`):**
   - Handles OS-object operations (`CreateProcess`, `CreateFile`, `CreateNamedPipe`,
     `CreateWindow`, `WaitForMultipleObjects`, registry, sockets).
   - Dispatches in `O(1)` via `handlers[opcode]` registered by each module during startup.
2. **Hot path (`src/core/hot_path`):**
   - Direct function pointers without central dispatch overhead.
   - Used for graphics (`DXVK -> winevulkan -> Mesa NVK`), FEX JIT & hardware exceptions,
     virtual memory operations, and uncontended synchronization.

## Scope boundaries (explicitly excluded)

To keep the binary lean and RAM usage low on Switch, the following legacy `autorun` components
are excluded from `carafe-runtime`:
- Autorun UI launcher (`launcher*.c`, SDL2, SDL2_ttf, embedded logo);
- Box64 (`wow64_box64*`, `arm64ec_box64*`) — FEX is the sole x86/x64 translator;
- USB mass-storage driver (`usb_storage.c`, `libusbhsfs`);
- Autorun diagnostic/updater utilities (`pe_real_report`, `dxvk_releases`, `game_fixes`,
  `forwarder`, `setup_boot`).

## Wine bridge strategy

`wine_bridge/` is a permanent, thin adaptation layer with no business logic inside Wine files.
- **Stage 1 (bootstrap):** connect `wine_bridge/` to the proven pinned Wine + prebuilt
  `horizon-dlls` base while moving all Horizon server/runtime logic into `src/modules/` with
  zero regressions in `Carafe Lab` and `Carafe Probe`.
- **Stage 2 (upstream readiness):** once all Wine-side hooks are reduced to minimal calls into
  `wine_bridge/`, retargeting to a newer upstream Wine release becomes an isolated task.
