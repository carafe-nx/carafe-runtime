# Carafe NSP entry loader

This is the Carafe loader from `runtime/loader` in Carafe revision
`d75bca202afe710125577f5e3e9131d3b273a459`. It starts the runtime NRO from
`romfs:/switch/wine/carafe-runtime.nro`. The loader uses the unmodified ISC
trampoline from nx-hbloader revision `82b95122c5ae8dc059bf23893ba7623c72c86773`.
No upstream patches are applied.

The loader also accepts the legacy `sdmc:/switch/wine/wine-nx-runtime.nro`
launch path in `romfs:/carafe/argv` and resolves it to the new NRO without
changing the game arguments.

Build in the Linux devkitPro container with devkitA64, libnx, `elf2nso`,
and `npdmtool` available:

```sh
cmake -S loader -B out -G Ninja -DCARAFE_ENABLE_LOADER=ON
cmake --build out --target carafe_loader
```

The build maps libnx's `typeof` spelling in its service macros to GCC's
`__typeof__`, which is available in C11 mode.

The target writes the NSO to `out/layout/exefs/main` and the application NPDM
to `out/layout/exefs/main.npdm`. The loader is off by default. A parent build
can include it with `add_subdirectory(loader)` and set
`CARAFE_LOADER_LAYOUT_DIR` to its layout staging directory.

`CARAFE_LOADER_TITLE_ID` defaults to `055d76078fd54000` and
`CARAFE_LOADER_ADDRESS_SPACE` defaults to `39`. Set the latter to `32` for the
32-bit layout without an alias region. Carafe and Carafe Lab can repatch these
fields per package.

The icon, logo, and startup animation are layout assets rather than loader
inputs. Carafe stages them from libnx's `default_icon.jpg` and its shared
`assets/switch/` directory, so the loader does not include them.
