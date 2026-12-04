# Carafe Runtime — Agent & Engineering Instructions

Read [docs/architecture.md](docs/architecture.md), [docs/module-contract.md](docs/module-contract.md),
and [docs/development.md](docs/development.md) before changing any code.

## Core principles

1. **Systemic fixes only.** Never add workarounds for specific games, tests, or `Carafe Probe`
   scenarios. Fix the underlying Windows/Horizon behavior.
2. **Respect Switch constraints.** Available RAM on Nintendo Switch is ~3.2 GiB and CPU is a
   4-core Cortex-A57. Avoid unnecessary allocations, extra copies, busy-wait polling, and
   unrelated dependencies.
3. **Preserve module boundaries.** Every module owns its state and exposes a minimal C ABI in
   `public/<name>.h`. Never include another module's `internal/` headers.
4. **Keep the hot path direct.** Graphics (`DXVK`/`winevulkan`/`Mesa`), FEX JIT/exceptions,
   memory allocation, and fast synchronization must never route through a central dispatcher.
5. **Design for future Rust migration.** Keep module boundaries clean C11 ABI (`extern "C"`
   compatible types, explicit ownership, no hidden macro magic) so individual modules can later
   be replaced by Rust `staticlib` crates one by one.

## Clean Code rules (Robert C. Martin)

- **Full, descriptive names.** Use clear domain names (`file_system`, `named_pipes`,
  `guest_process`, `window_station`), never cryptic abbreviations (`fs`, `np`, `gp`, `ws`).
- **Small, single-responsibility functions.** Keep functions focused on one level of abstraction.
  Prefer early returns over nested `if`/`else` blocks.
- **No magic numbers.** Name protocol opcodes, flags, buffer limits, and NTSTATUS codes with
  explicit constants or enums.
- **Explicit error handling.** Return explicit status codes (`RuntimeStatus` / NTSTATUS); never
  silently ignore failed allocations, locks, or I/O.
- **Strict compiler hygiene:** C11 (`-std=c11 -Wall -Wextra -Werror`), zero warnings.

## Comments policy

- **No comments in `.c` implementation files.** Code must be self-explanatory through naming and
  structure. Do not add explanatory `//` or `/* */` comments inside function bodies.
- **Public headers (`public/<name>.h`) only:** concise contract comments describing what a
  function or type does, its parameters, ownership, and error returns. No history, rationale,
  ticket IDs, or "otherwise it would..." commentary.
- Do not modify or reformat third-party license headers or vendored upstream files.

## Repository & Git conventions

- **Line endings:** `LF` for all text files; upstream `.patch` files stored byte-for-byte.
- **Commits:** Conventional Commits, one English line (`type(scope): description`).
- **No binaries or secrets:** never commit firmware, keys, games, NSPs, or build outputs.
- **External components:** never edit upstream checkouts directly; put patches for `fex`, `dxvk`,
  `dxwrapper`, and `wine_pe` into `components/<name>/patches/`.

## Verification requirements

Every non-trivial change must be verified at the appropriate level before completion:
1. Host unit tests for touched modules (`tests/`).
2. Clean Docker build producing `layout/` and `symbols/`.
3. Live verification in `Carafe Lab` (and `Carafe Probe` for Windows/D3D9 API changes) before
   claiming runtime compatibility.
