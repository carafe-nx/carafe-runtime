# Module Contract

Every module in `src/modules/`, `src/extensions/`, and external developer directories follows the
same layout and registration contract.

## Directory layout

```text
<module_name>/
├── CMakeLists.txt
├── public/
│   └── <module_name>.h      # Only header allowed to be included by other modules
├── internal/
│   └── *.c / *.h            # Private implementation; external #include is forbidden
└── module.c                 # Exports RuntimeModule and calls CARAFE_REGISTER_MODULE
```

Rules:
- Only `public/<module_name>.h` is added to the target's `PUBLIC` include path.
- `internal/` is strictly `PRIVATE` to that module's CMake target.
- A module may depend only on `src/core/` and the `public/` headers of modules listed in its
  `dependencies` array. Circular dependencies are forbidden.

## C ABI contract (`src/core/module.h`)

```c
typedef struct RuntimeContext RuntimeContext;
typedef struct ServerBus ServerBus;
typedef struct HotPath HotPath;
typedef struct GuestProcess GuestProcess;

typedef struct RuntimeModule {
    const char *name;
    const char *const *dependencies;
    int  (*initialize)(RuntimeContext *context);
    int  (*register_handlers)(ServerBus *bus, HotPath *hot_path);
    void (*on_process_created)(RuntimeContext *context, GuestProcess *process);
    void (*on_process_exited)(RuntimeContext *context, GuestProcess *process);
    void (*shutdown)(RuntimeContext *context);
} RuntimeModule;
```

Lifecycle order guaranteed by `src/core/runtime.c`:
1. Discover all registered `RuntimeModule` descriptors from the `.carafe_modules` ELF section.
2. Validate unique names and topologically sort by `dependencies` (fail fast on missing or
   cyclic dependencies).
3. Call `initialize` in dependency order.
4. Call `register_handlers` so each module registers its `server_bus` opcodes and `hot_path`
   function pointers.
5. Notify `on_process_created` / `on_process_exited` on every guest process lifecycle transition.
6. Call `shutdown` in reverse dependency order.

## Auto-registration and external modules

Modules register themselves without editing `src/main.c`:

```c
CARAFE_REGISTER_MODULE(named_pipes_module);
```

Under the hood, `CARAFE_REGISTER_MODULE` places a pointer to the `RuntimeModule` into a
dedicated linker section (`.carafe_modules`). At startup, `src/main.c` iterates from
`__start_carafe_modules` to `__stop_carafe_modules`.

External developers pass `-DCARAFE_EXTERNAL_MODULES_DIR=/path/to/modules` at configure time:
CMake discovers each subdirectory containing a `CMakeLists.txt`, links it against
`carafe_runtime_sdk`, and preserves its registration section automatically.

## Future Rust module compatibility

Because every module boundary is a plain C11 struct (`RuntimeModule`) and `extern "C"` function
pointers with explicit ownership, any module can later be reimplemented in Rust as a `staticlib`
exporting the same C symbols and linked in place of its C implementation without touching callers.
