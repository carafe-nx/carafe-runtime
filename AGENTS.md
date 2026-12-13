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

## Clean Code & Clean Architecture (Robert C. Martin, C11)

### Naming

- **Full, descriptive domain names:** name variables, parameters, functions, and fields for what
  they represent (`cursor_x`, `row_index`, `entry_count`, `descriptor`, `buffer_size`,
  `file_system`, `named_pipes`, `guest_process`, `window_station`).
- **Zero single-letter or cryptic names:** never introduce `x`, `y`, `i`, `p`, `d`, `rc`, `fs`,
  `np`, or `ws` in new or modified code.

### Functions

- **Single responsibility, one level of abstraction:** each function performs one cohesive task;
  extract sub-steps into well-named helpers.
- **Measurable bounds:** function body `<= 60` lines; block nesting depth `<= 3`; parameter count
  `<= 5` (group larger parameter sets into an explicit `struct`).
- **Flat control flow:** prefer early returns and guard clauses over nested `if`/`else` ladders.
- **No boolean behavior flags:** split functions that take a `bool` mode switch into two distinct
  functions with clear names.
- **Command-Query Separation:** queries return state without mutating it; commands mutate state
  and return an explicit `RuntimeStatus` or `NTSTATUS`. Never silently ignore failed allocations,
  locks, or I/O.
- **Strict compiler hygiene:** C11 (`-std=c11 -Wall -Wextra -Werror`), zero warnings.

### Files, Modules & SOLID

- **File size:** keep every new `.c` file `<= 500` lines; split cohesive responsibilities into
  dedicated files inside `internal/`.
- **Dependency Rule:** callers and `wine_bridge` depend only on a module's domain contract in
  `public/<module>.h`, never on `internal/` headers, storage formats, or backing layers such as
  `game.pak`.
- **DRY & no magic numbers:** extract duplicated conditional branches into shared helpers; name all
  protocol opcodes, flags, buffer limits, and `NTSTATUS` codes with explicit constants or enums.

## Comments policy

- **Zero comments in `.c` implementation files:** code must be self-explanatory through naming and
  structure. Never add `//` or `/* */` comments in `.c` files.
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

## Definition of Done

A branch is ready only when every applicable gate passes:
1. `py -3 scripts/check-boundaries.py` passes with zero boundary, comment, or line-ending errors.
2. `py -3 scripts/check-quality.py` passes with zero regressions against `scripts/quality-baseline.json`.
3. Host `ctest` suite passes (`CARAFE_HOST_TESTS=ON`), including boundary and quality checks.
4. Clean Docker build produces `layout/` and `symbols/` with zero compiler warnings.
5. For Switch, memory, or filesystem changes: live verification in `Carafe Lab` on target and
   reference games (and `Carafe Probe` for Windows/D3D9 API changes).
