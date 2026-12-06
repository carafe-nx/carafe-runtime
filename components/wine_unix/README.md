# Pinned Wine Unix frontend

Stage 1B builds the Switch-side Wine frontend from the same
`autorunhq/autorun@636913ca46a3638018b3ea56995d6852db9f0165` pin as
[`wine_pe`](../wine_pe/README.md). It generates protocol-963
`wine/server_protocol.h`, `dlls/ntdll/ntsyscalls.h`, and
`dlls/win32u/win32syscalls.h` with the pinned Wine generators, and runs Wine's
`include/all` target for the generated COM headers. The three ABI headers
are exported in `headers/`. No PE DLLs are built here.

The archive source lists follow the reference Switch build in
`carafe/runtime/Makefile` and Autorun's `horizon-wine/CMakeLists.txt`, with
these boundaries:

| Archive | Contents |
| --- | --- |
| `libcarafe_wine_ntdll_unix.a` | AArch64 ntdll syscall dispatch, loader, PE loader compatibility, client-side server transport and Unix adapters. FEX call sites are enabled, but the translator is external. |
| `libcarafe_wine_win32u.a` | Win32 syscall dispatch, USER/GDI and the software DIB rasterizer, plus Wine's winnx image/surface glue. |
| `libcarafe_wine_gpu_unix.a` | winevulkan and opengl32 Unix thunks, with the original Switch names for native and WoW64 dispatch tables and WoW64 counts. |
| `libcarafe_wine_crypt32_unix.a` | The reference Switch crypt32 tables matching `dlls/crypt32/crypt32_private.h`. The process attach/detach entries succeed as in the pinned runtime. The other six entries remain unimplemented. This is not a Unix crypto backend or the stock Unix `crypt32/unixlib.c`. |

`src/modules/` owns guest objects and platform state, including memory and
sections, processes/threads, synchronization, pipes and async I/O, file
systems, registry, networking, windowing/input, audio, graphics, and FEX
translation. The archives retain the pinned call sites and any code mixed with
those Wine-facing entry points. They do not compile Autorun's in-process
Horizon server (`horizon.c`, `horizon_network.c`, `horizon_nsi.c`), its
runtime startup, memory or compositor backend, or the native network, audio,
media and input Unix-call providers. [The bridge](../../src/wine_bridge/README.md)
must route those provider contracts to the modules. Graphics, VM and FEX
hot paths still need direct adapters.

The component does not build Box64, SDL2 or SDL2_ttf, `usb_storage.c`, any
launcher, forwarder, `pe_real_report`, `dxvk_releases`, the legacy overlay or
LSFG. It does not configure the upstream Switch executable or use its
forwarder generator.

## Build and consume

In the pinned Linux runtime Docker image, mount a named volume at `/build`
and the repository at `/source`. A read-only Carafe checkout may also be
mounted and passed as `CARAFE_SOURCE_DIR`. The script reads the pinned Git
commit from its `external/autorun` checkout, never the dirty working tree.
Without that object it fetches the pin into a bare Git cache on the volume.

```sh
CARAFE_SOURCE_DIR=/carafe JOBS=2 bash /source/components/wine_unix/build.sh /build/components
```

The root argument is any build directory under the `/build` volume. The
script puts its archives, generated headers, source snapshot, objects,
content-hash `build.stamp`, and `wine_unix_exports.cmake` in
`<build-root>/wine_unix/`. It serializes concurrent builds of that cache.
The development image supplies devkitA64, libnx, Switch Mesa/FreeType headers
and LLVM-MinGW. LLVM-MinGW is used by Wine's header configuration only.

The built-in patches are numbered `0001` through `0076` and applied in
filename order to the volume copy.
`0001` isolates the reference crypt32 tables from Winsock. `0002` removes
the residual Box64 exit trace from ntdll.
`0020` is a byte-for-byte copy of Carafe's Autorun patch `0129`. It fills
the Wine client's I/O status block for immediate server completions.
Wave 19A's imported and adapted Wine frontend patches are accounted for in
[`PATCH-AUDIT.md`](PATCH-AUDIT.md). Additional Wine Unix patches in
`${CARAFE_EXTRA_PATCHES_DIR}/wine_unix/*.patch` run afterward and invalidate
the cache if changed. They must preserve protocol 963.

The `CARAFE_ENABLE_WINE_UNIX=ON` integration can include the generated manifest
and link the imported frontend target to the final executable. Link the
header-only target to the bridge codec target if compiled separately.

```cmake
include("${wine_unix_build_directory}/wine_unix_exports.cmake")
target_link_libraries(carafe-runtime PRIVATE carafe_wine_unix::frontend)
target_link_libraries(carafe_wine_bridge PRIVATE carafe_wine_unix::abi)
```

The frontend target groups the four static archives and explicitly retains
the three Unix-call table providers, even when the bridge looks them up via
weak references. It does not link system portlibs or provide a substitute for
`wine_bridge_run_frontend`, the protocol codecs, or native platform hooks.
The frontend build maps the pinned patches' legacy runtime hook names to
the corresponding `carafe_runtime_*` symbols without editing the patches.

The bridge still needs these provider groups:

| Boundary | Representative unresolved entry points |
| --- | --- |
| Server transport and fd ownership | `horizon_server_connect`, `horizon_server_sync_call`, `horizon_server_send_fd`, `horizon_server_receive_fd` |
| VM, synchronization, registry and process/thread lifetime | `horizon_mmap`, `horizon_mprotect`, `horizon_futex_wait`, `horizon_registry_flush`, `horizon_capture_context`, `wine_nx_thread_register` |
| PE startup and FEX | `init_user_process_params`, `RtlExitUserThread`, `wine_nx_fex_unix_funcs`, `horizon_protect_fex_page` |
| Graphics, windowing and input | `wine_nx_gl_acquire_window`, `wine_nx_fb_present`, `wine_nx_layer_update`, `wine_nx_input_take`, `wine_nx_osk_visible` |
| Other DLL Unix-call tables | Native and WoW64 tables and counts for Winsock, DNS, Switch audio, WMA, media and XInput |

The final link also needs the Switch SDK libraries, including libnx,
FreeType and Mesa EGL/NVK. None of these native or SDK dependencies is
replaced with symbols that just make the runtime link. Compilation of the
archives is not evidence that a guest can boot.
